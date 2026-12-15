namespace mdbxc {

    inline TableOpenStatus TransactionTable::open(std::shared_ptr<Connection> connection,
                                                  const std::string& name, TableOpenMode mode,
                                                  const Transaction& txn, TableKeyOrder order) {
        if (detail::bounded_read_in_progress()) return TableOpenStatus::InvalidTransaction;
        m_activation = TransactionActivationId::Inactive;
        if (mode != TableOpenMode::Existing && mode != TableOpenMode::CreateOnly) {
            throw std::invalid_argument("Unknown table open mode");
        }
        if (!connection || !connection->owns_active_transaction(txn) ||
            (mode == TableOpenMode::CreateOnly && txn.mode() != TransactionMode::WRITABLE)) {
            return TableOpenStatus::InvalidTransaction;
        }
        if (name.empty() || name.find('\0') != std::string::npos || is_reserved_dbi_name(name)) {
            return TableOpenStatus::InvalidName;
        }
        if (order != TableKeyOrder::Bytewise && order != TableKeyOrder::UInt64) {
            return TableOpenStatus::FlagsMismatch;
        }
        m_connection = std::move(connection);
        m_name = name;
        m_order = order;
        const int max_key = mdbx_env_get_maxkeysize_ex(m_connection->env_handle(), MDBX_DB_DEFAULTS);
        if (max_key < 0) throw MdbxException("Invalid environment key limit");
        m_max_key = static_cast<std::size_t>(max_key);
        if (name.size() > m_max_key) return TableOpenStatus::InvalidName;
        checked_external_txn(txn.handle());
        const auto expected = order == TableKeyOrder::UInt64 ? MDBX_INTEGERKEY : MDBX_DB_DEFAULTS;
        m_dbi_flags = static_cast<std::uint32_t>(expected);
        auto flags = expected;
        if (mode == TableOpenMode::CreateOnly) {
#       if MDBXC_SYNC_ENABLED
            m_connection->validate_sync_dbi_write(txn.handle(), m_name, sync::ChangeOpType::Put);
#       endif
            flags = static_cast<MDBX_db_flags_t>(expected | MDBX_CREATE);
        }
        const auto status = m_connection->bind_table(name, txn, flags, true, m_dbi);
        if (status != TableOpenStatus::Opened) return status;
        if (order == TableKeyOrder::UInt64 && mode == TableOpenMode::Existing) {
            // INTEGERKEY also supports 32-bit keys. Check before any typed seek.
            CursorGuard cursor;
            check_mdbx(mdbx_cursor_open(txn.handle(), m_dbi, cursor.out()), "Inspect integer key width");
            MDBX_val first{}, value{};
            const int rc = mdbx_cursor_get(cursor.get(), &first, &value, MDBX_FIRST);
            if (rc != MDBX_NOTFOUND) {
                check_mdbx(rc, "Read first integer key");
                if (first.iov_len != sizeof(std::uint64_t)) return TableOpenStatus::FlagsMismatch;
            }
        }
        m_activation = txn.activation_id();
        return TableOpenStatus::Opened;
    }

    inline bool TransactionTable::active(const Transaction& txn) const {
        return !detail::bounded_read_in_progress() && txn.is_active(m_activation) &&
               m_connection && m_connection->owns_active_transaction(txn);
    }

    inline void TransactionTable::require_write(const Transaction& txn) const {
        if (!active(txn) || txn.mode() != TransactionMode::WRITABLE) {
            throw std::logic_error("TransactionTable requires its original active write transaction");
        }
        checked_external_txn(txn.handle());
    }

    inline std::uint64_t TransactionTable::count(const Transaction& txn) const {
        if (!active(txn)) throw std::logic_error("Inactive TransactionTable");
        MDBX_stat stat{};
        check_mdbx(mdbx_dbi_stat(txn.handle(), m_dbi, &stat, sizeof(stat)), "TransactionTable count");
        return stat.ms_entries;
    }

    inline MDBX_val TransactionTable::input(MappedBytes bytes) {
        if (!bytes.data && bytes.size) throw std::invalid_argument("Null non-empty byte span");
        return MDBX_val{const_cast<unsigned char*>(bytes.data), bytes.size};
    }

    inline MappedBytes TransactionTable::view(const MDBX_val& v) {
        return MappedBytes{static_cast<const unsigned char*>(v.iov_base), v.iov_len};
    }

    inline MDBX_val TransactionTable::prepare_key(MappedBytes bytes, std::uint64_t& aligned) const {
        if (m_order == TableKeyOrder::Bytewise) return input(bytes);
        if (bytes.size != sizeof(aligned) || !bytes.data) {
            throw std::invalid_argument("Expected a native uint64_t key");
        }
        std::memcpy(&aligned, bytes.data, sizeof(aligned));
        return MDBX_val{&aligned, sizeof(aligned)};
    }

    inline bool TransactionTable::admit_key(MappedBytes bytes, ReadBudget& budget) const {
        if (budget.exhausted()) return false;
        if (bytes.size > budget.m_limits.max_key_bytes) return budget.refuse();
        if (bytes.size > m_max_key) {
            throw std::length_error("Key exceeds environment limit");
        }
        return true;
    }

    inline bool TransactionTable::put(MappedBytes key, MappedBytes value, MDBX_put_flags_t flags,
                                      const Transaction& txn) const {
        require_write(txn);
        std::uint64_t aligned;
        const MDBX_val k = prepare_key(key, aligned);
        MDBX_val v = input(value);
#       if MDBXC_SYNC_ENABLED
        m_connection->validate_sync_dbi_write(txn.handle(), m_name, sync::ChangeOpType::Put);
#       endif
        const int rc = mdbx_put(txn.handle(), m_dbi, &k, &v, flags);
        if ((rc == MDBX_KEYEXIST && flags == MDBX_NOOVERWRITE) ||
            (rc == MDBX_NOTFOUND && flags == MDBX_CURRENT)) return false;
        check_mdbx(rc, "TransactionTable put");
#       if MDBXC_SYNC_ENABLED
        record_op_from_views(txn.handle(), sync::ChangeOpType::Put, k, v);
#       endif
        return true;
    }

    inline bool TransactionTable::erase(MappedBytes key, const Transaction& txn) const {
        require_write(txn);
        std::uint64_t aligned;
        const MDBX_val k = prepare_key(key, aligned);
#       if MDBXC_SYNC_ENABLED
        m_connection->validate_sync_dbi_write(txn.handle(), m_name, sync::ChangeOpType::Delete);
#       endif
        const int rc = mdbx_del(txn.handle(), m_dbi, &k, nullptr);
        if (rc == MDBX_NOTFOUND) return false;
        check_mdbx(rc, "TransactionTable erase");
#       if MDBXC_SYNC_ENABLED
        record_op_from_views(txn.handle(), sync::ChangeOpType::Delete, k, {});
#       endif
        return true;
    }

} // namespace mdbxc
