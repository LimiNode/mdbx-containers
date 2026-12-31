        /// \memberof mdbxc::KeyValueTable
        /// \brief Attach a standalone map on a new exclusive Checked connection.
        /// \param config Connection settings. Default Unchecked is upgraded locally to Checked.
        /// \param name Exact application DBI name.
        /// \return Map owning its connection; no reader remains active.
        /// \throws MdbxException on missing, unmarked, incompatible or unavailable storage.
        /// \throws std::invalid_argument for a creation request or an invalid name or path.
        /// \note Never initializes, adopts or creates a map. For several maps use one
        /// Checked connection and open_existing in one reader. Verify application metadata
        /// separately; the physical contract does not establish application ownership.
        static KeyValueTable open_checked_existing(Config config, const std::string& name) {
            if ((config.storage_mode != StorageMode::Unchecked && config.storage_mode != StorageMode::Checked) ||
                config.pathname.empty() || config.pathname.find('\0') != std::string::npos)
                throw std::invalid_argument("Checked attach requires an existing path and no initialization");
            config.storage_mode = StorageMode::Checked;
            auto connection = Connection::create(config);
            auto reader = connection->transaction(TransactionMode::READ_ONLY);
            auto table = open_existing(connection, name, reader);
            reader.commit();
            return table;
        }

        /// \memberof mdbxc::KeyValueTable
        /// \brief Open a committed table using the caller's reader. No implicit creation.
        /// \param conn Shared environment, stable for the lifetime of the returned table.
        /// \param name Exact application DBI name.
        /// \param reader Active read-only transaction on this connection.
        /// \return Ordinary map with verified built-in order, reusable across transactions.
        /// \throws MdbxException if missing, incompatible or not provably built-in.
        /// \throws std::invalid_argument for a foreign, inactive or writable transaction.
        /// \note Strict first opens establish their own comparator evidence.
        /// If an ordinary wrapper or managed sync binds first, enable
        /// \c Config::track_table_bindings before connecting.
        /// \warning Do not drop, close or rebind the DBI behind this wrapper,
        /// including by reconnecting the same Connection. An empty INTEGERKEY
        /// DBI has no stored width to inspect; all users must agree on one KeyT.
        static KeyValueTable open_existing(std::shared_ptr<Connection> conn, const std::string& name,
                                           const Transaction& reader) {
            KeyValueTable table;
            table.open_strict(std::move(conn), name, reader, false);
            return table;
        }

        /// \memberof mdbxc::KeyValueTable
        /// \brief Create a table and insert initial rows in one caller-owned writer.
        /// \param conn Shared open connection.
        /// \param name New application DBI name.
        /// \param writer Active managed writer. Commit only after the complete schema is ready.
        /// \param initial Small, distinct seed rows in a deterministic codec.
        /// \throws MdbxException for an existing name, duplicate key or storage error.
        /// \throws std::invalid_argument for an invalid writer or name.
        /// \post Each seed value matches its serialized bytes in this writer.
        /// Only the caller's commit publishes all created DBIs and their rows.
        /// \note With raw capture, seeds produce ordinary puts. Creating an
        /// empty DBI alone does not publish its name to incremental replicas.
        /// \warning On failure roll back the whole initialization. No provisional table escapes.
        static void create_only(std::shared_ptr<Connection> conn, const std::string& name,
                                Transaction& writer, std::initializer_list<value_type> initial = {}) {
            KeyValueTable table;
            if (!conn || !conn->owns_active_transaction(writer) ||
                writer.mode() != TransactionMode::WRITABLE || detail::bounded_read_in_progress())
                throw std::invalid_argument("Active local writer required for schema creation");
            try {
                table.open_strict(std::move(conn), name, writer, true);
                for (const auto& entry : initial) {
                    if (!table.db_insert_if_absent(entry.first, entry.second, writer.handle()))
                        throw MdbxException("Duplicate initial key", MDBX_KEYEXIST);
                }
                // Check the final bytes after all inserts while the caller can still abort.
                // This is not a durability check or an independent codec validation.
                for (const auto& entry : initial) {
                    SerializeScratch scratch;
                    const auto expected = serialize_value(entry.second, scratch);
                    ReadBudget budget(ReadLimits{});
                    bool match = false;
                    const auto status = table.with_value_view(entry.first, budget, [&match, &expected](MappedBytes bytes) {
                        match = bytes.size == expected.iov_len &&
                            (!bytes.size || std::memcmp(bytes.data, expected.iov_base, bytes.size) == 0);
                    }, writer);
                    if (status != ReadStatus::Complete || !match)
                        throw MdbxException("Initial row readback failed", MDBX_CORRUPTED);
                }
            } catch (...) {
                if (writer.is_active_on_this_thread()) writer.mark_uncommittable();
                throw;
            }
        }

        /// \memberof mdbxc::KeyValueTable
        /// \brief Read physical string bytes without a temporary key or value copy.
        /// \tparam Visitor Callable returning false to stop.
        /// \param key Physical string key.
        /// \param budget Shared physical read budget.
        /// \param visitor Synchronous borrowed-value consumer.
        /// \param txn Active local guard.
        /// \return Completion, refusal, miss, limit or visitor stop.
        template<class Visitor>
        ReadStatus with_bytes(MappedBytes key, ReadBudget& budget, Visitor&& visitor,
                              const Transaction& txn) const {
            const auto status = admit_bytes(txn, budget);
            if (status != ReadStatus::Complete) return status;
            const auto k = input(key);
            if (!within_limit(k, budget)) return ReadStatus::LimitExceeded;
            detail::BoundedReadScope scope;
            return point(m_dbi, k, budget, txn, txn.activation_id(), [&visitor](const MDBX_val& v) {
                return visitor(mapped_bytes(v)) ? ReadStatus::Complete : ReadStatus::Stopped;
            });
        }

        /// \memberof mdbxc::KeyValueTable
        /// \brief Seek to the matching interval when order is proven; otherwise filter all keys.
        /// \tparam Visitor Callable returning false to stop.
        /// \param prefix Physical string prefix, possibly empty.
        /// \param budget Shared physical read budget.
        /// \param visitor Synchronous consumer of borrowed key and value.
        /// \param txn Active local guard.
        /// \param reverse Walk in descending table order.
        /// \return Completion, refusal, limit or visitor stop.
        template<class Visitor>
        ReadStatus scan_prefix(MappedBytes prefix, ReadBudget& budget, Visitor&& visitor,
                               const Transaction& txn, bool reverse = false) const {
            const auto status = admit_bytes(txn, budget);
            if (status != ReadStatus::Complete) return status;
            const auto bytes = input(prefix);
            if (!within_limit(bytes, budget)) return ReadStatus::LimitExceeded;
            detail::BoundedReadScope scope;
            const auto activation = txn.activation_id();
            if (!m_strict_order)
                return scan(m_dbi, {}, reverse ? MDBX_LAST : MDBX_FIRST, reverse, &bytes, nullptr,
                            true, budget, visitor, txn, activation);
            auto start = bytes;
            auto op = prefix.size ? MDBX_SET_RANGE : MDBX_FIRST;
            std::vector<unsigned char> end;
            if (reverse) {
                std::size_t n = prefix.size;
                while (n && prefix.data[n - 1] == 0xff) --n;
                if (!n) op = MDBX_LAST;
                else {
                    end.assign(prefix.data, prefix.data + n);
                    ++end.back();
                    start = MDBX_val{end.data(), n};
                    op = MDBX_TO_KEY_LESSER_THAN;
                }
            }
            return scan(m_dbi, start, op, reverse, &bytes, nullptr, false, budget, visitor, txn, activation);
        }

        /// \memberof mdbxc::KeyValueTable
        /// \brief Seek within a physical byte prefix, in either direction.
        /// \tparam Visitor Callable returning false to stop.
        /// \param prefix Physical prefix. Empty selects scan_from() semantics.
        /// \param from Full physical key, not a suffix. It need not exist.
        /// \param budget Shared physical read budget.
        /// \param visitor Synchronous consumer of borrowed key and value.
        /// \param txn Active local guard.
        /// \param reverse Walk towards lower keys.
        /// \param exclusive Skip an equal continuation key, if any.
        /// \return As for scan_from(); a nonempty prefix requires the proven
        ///         byte order of open_existing() or returns ReadStatus::IncompatibleTable.
        /// \throws std::invalid_argument for a null nonempty span or a key outside the prefix.
        /// \throws std::length_error for a seek key beyond the environment limit.
        /// \warning Keep both input spans valid and unchanged until this call returns.
        /// \note The continuation length limits are checked before comparing its bytes.
        /// \note Use scan_prefix() without a start key for the first page. A boundary
        /// probe costs no records or bytes, but still requires an available probe.
        template<class Visitor>
        ReadStatus scan_prefix(MappedBytes prefix, MappedBytes from, ReadBudget& budget,
                               Visitor&& visitor, const Transaction& txn,
                               bool reverse = false, bool exclusive = false) const {
            const auto status = admit_bytes(txn, budget);
            if (status != ReadStatus::Complete) return status;
            const auto bytes = input(prefix);
            const auto k = input(from);
            if (from.size < prefix.size)
                throw std::invalid_argument("Continuation key is outside the prefix");
            if (prefix.size && !m_strict_order) return ReadStatus::IncompatibleTable;
            // A valid continuation includes the entire prefix, so one size check covers both.
            if (!within_limit(k, budget)) return ReadStatus::LimitExceeded;
            if (prefix.size && std::memcmp(from.data, prefix.data, prefix.size) != 0)
                throw std::invalid_argument("Continuation key is outside the prefix");
            detail::BoundedReadScope scope;
            return scan(m_dbi, k, seek_op(reverse, exclusive), reverse, &bytes, nullptr, false,
                        budget, visitor, txn, txn.activation_id());
        }

        /// \memberof mdbxc::KeyValueTable
        /// \brief Visit a byte-key suffix or reversed prefix, starting at an arbitrary key.
        /// \tparam Visitor Callable returning false to stop.
        /// \param from Physical key used for the seek.
        /// \param budget Shared physical read budget.
        /// \param visitor Synchronous consumer of borrowed key and value.
        /// \param txn Active local guard.
        /// \param reverse Walk towards lower keys.
        /// \param exclusive Skip an equal key, if any.
        /// \return Completion, refusal, limit or visitor stop.
        template<class Visitor>
        ReadStatus scan_from(MappedBytes from, ReadBudget& budget, Visitor&& visitor, const Transaction& txn,
                             bool reverse = false, bool exclusive = false) const {
            const auto status = admit_bytes(txn, budget);
            if (status != ReadStatus::Complete) return status;
            const auto k = input(from);
            if (!within_limit(k, budget)) return ReadStatus::LimitExceeded;
            detail::BoundedReadScope scope;
            return scan(m_dbi, k, seek_op(reverse, exclusive), reverse, nullptr, nullptr, false,
                        budget, visitor, txn, txn.activation_id());
        }

        /// \memberof mdbxc::KeyValueTable
        /// \brief Insert caller-encoded string bytes without a temporary owning copy.
        /// \param key Physical key.
        /// \param value Physical value.
        /// \param txn Active managed writer.
        /// \return False for an existing key.
        bool insert_bytes(MappedBytes key, MappedBytes value, const Transaction& txn) const {
            return write_bytes(key, value, MDBX_NOOVERWRITE, txn);
        }

        /// \memberof mdbxc::KeyValueTable
        /// \brief Insert or replace caller-encoded string bytes.
        /// \param key Physical key.
        /// \param value Physical value.
        /// \param txn Active managed writer.
        /// \return True on success.
        bool store_bytes(MappedBytes key, MappedBytes value, const Transaction& txn) const {
            return write_bytes(key, value, MDBX_UPSERT, txn);
        }

        /// \cond
    private:
        bool m_strict_order = false;
        KeyValueTable() = default;

        static MDBX_cursor_op seek_op(bool reverse, bool exclusive) noexcept {
            if (reverse) return exclusive ? MDBX_TO_KEY_LESSER_THAN : MDBX_TO_KEY_LESSER_OR_EQUAL;
            return exclusive ? MDBX_SET_UPPERBOUND : MDBX_SET_RANGE;
        }

        void open_strict(std::shared_ptr<Connection> conn, const std::string& name,
                         const Transaction& txn, bool create) {
            if (!conn || !conn->owns_active_transaction(txn) || detail::bounded_read_in_progress() ||
                txn.mode() != (create ? TransactionMode::WRITABLE : TransactionMode::READ_ONLY))
                throw std::invalid_argument("Invalid transaction for table initialization");
            if (name.empty() || name.find('\0') != std::string::npos || is_reserved_dbi_name(name))
                throw std::invalid_argument("Invalid application table name");
            m_connection = std::move(conn);
            m_generation = m_connection->environment_generation();
            m_name = name;
            const auto flags = get_mdbx_flags<KeyT>();
            m_dbi_flags = flags;
            using Expected = detail::storage_v1::MapExpectation<Options>;
            if (m_connection->checked_storage()) {
                detail::storage_v1::MapFormat format;
                detail::storage_v1::require(Expected::template describe<KeyT, ValueT>(format),
                                            "MXCT: unsupported key/value codec");
                m_association = m_connection->bind_checked_map(
                    name, txn, create ? flags | MDBX_CREATE : flags, format, create, m_dbi);
            } else {
                detail::storage_v1::require(!Expected::requires_checked, "MXCT: codec contract needs checked storage");
                open_unchecked_strict(name, txn, create, flags);
                check_binding_width(txn, create, flags);
            }
            m_strict_order = true;
            m_builtin_order = true;
        }

        void open_unchecked_strict(const std::string& name, const Transaction& txn, bool create,
                                   MDBX_db_flags_t flags) {
            checked_external_txn(txn.handle());
#           if MDBXC_SYNC_ENABLED
            if (create) m_connection->validate_sync_dbi_write(txn.handle(), name, sync::ChangeOpType::Put);
#           endif
            const auto status = m_connection->bind_table(name, txn, create ? (flags | MDBX_CREATE) : flags,
                                                         true, m_dbi);
            if (status == TableOpenStatus::NotFound)
                throw MdbxException("Table does not exist", MDBX_NOTFOUND);
            if (status == TableOpenStatus::AlreadyExists)
                throw MdbxException("Table already exists", MDBX_KEYEXIST);
            if (status != TableOpenStatus::Opened)
                throw MdbxException("Unverified order or incompatible flags", MDBX_INCOMPATIBLE);
        }

        void check_binding_width(const Transaction& txn, bool create, MDBX_db_flags_t flags) {
            if (!create && (flags & MDBX_INTEGERKEY)) {
                CursorGuard cursor;
                check_mdbx(mdbx_cursor_open(txn.handle(), m_dbi, cursor.out()), "Inspect key width");
                MDBX_val first{}, value{};
                const int rc = mdbx_cursor_get(cursor.get(), &first, &value, MDBX_FIRST);
                if (rc != MDBX_NOTFOUND) {
                    check_mdbx(rc, "Read first integer key");
                    const auto width = std::is_floating_point<KeyT>::value ?
                        sizeof(KeyT) : mdbx_integer_key_storage_size<KeyT>::value;
                    if (first.iov_len != width)
                        throw MdbxException("Incompatible integer key width", MDBX_INCOMPATIBLE);
                }
            }
        }

        static void require_string_codec() {
            static_assert(std::is_same<KeyT, std::string>::value && std::is_same<ValueT, std::string>::value,
                          "Physical access requires a string-to-string map");
        }
        ReadStatus admit_bytes(const Transaction& txn, ReadBudget& budget) const {
            require_string_codec();
            const auto status = admit_bounded_read(txn);
            if (status != ReadStatus::Complete) return status;
            return budget.exhausted() ? ReadStatus::LimitExceeded : ReadStatus::Complete;
        }
        static MDBX_val input(MappedBytes bytes) {
            if (!bytes.data && bytes.size) throw std::invalid_argument("Null non-empty byte span");
            return MDBX_val{const_cast<unsigned char*>(bytes.data), bytes.size};
        }
        bool within_limit(const MDBX_val& key, ReadBudget& budget) const {
            if (key.iov_len > budget.m_limits.max_key_bytes) return budget.refuse();
            const auto maximum = mdbx_env_get_maxkeysize_ex(m_connection->env_handle(), MDBX_DB_DEFAULTS);
            if (maximum < 0 || key.iov_len > static_cast<std::size_t>(maximum))
                throw std::length_error("Key exceeds environment limit");
            return true;
        }

        bool write_bytes(MappedBytes key, MappedBytes value, MDBX_put_flags_t flags, const Transaction& txn) const {
            require_string_codec();
            detail::reject_mapped_read_reentry();
            if (!m_connection->owns_active_transaction(txn) || txn.mode() != TransactionMode::WRITABLE)
                throw std::invalid_argument("Active local writer required");
            if (dbi_flags() != MDBX_DB_DEFAULTS)
                throw std::invalid_argument("Physical string writes require a single byte-key table");
            checked_external_txn(txn.handle());
            const auto k = input(key), v = input(value);
#           if MDBXC_SYNC_ENABLED
            m_connection->validate_sync_dbi_write(txn.handle(), m_name, sync::ChangeOpType::Put);
#           endif
            return put_entry(*this, k, v, flags, txn.handle());
        }

        static bool put_entry(const BaseTable& table, MDBX_val k, MDBX_val v,
                              MDBX_put_flags_t flags, MDBX_txn* txn) {
            // Strict calls preflight before mutation. Ordinary no-ops must not invalidate the writer.
            SerializeScratch owner;
            if (!table.m_builtin_order && flags != MDBX_NOOVERWRITE)
                dbi_detail::preserve_key(txn, table.m_dbi, k, owner);
            const int rc = mdbx_put(txn, table.m_dbi, &k, &v, flags);
            if ((rc == MDBX_KEYEXIST && flags == MDBX_NOOVERWRITE) ||
                (rc == MDBX_NOTFOUND && flags == MDBX_CURRENT)) return false;
            check_mdbx(rc, "Failed key-value put");
#           if MDBXC_SYNC_ENABLED
            table.record_op_from_views(txn, sync::ChangeOpType::Put, k, v);
#           endif
            return true;
        }
        static bool erase_entry(const BaseTable& table, MDBX_val k, MDBX_txn* txn) {
            SerializeScratch owner;
            if (!table.m_builtin_order) dbi_detail::preserve_key(txn, table.m_dbi, k, owner);
            const int rc = mdbx_del(txn, table.m_dbi, &k, nullptr);
            if (rc == MDBX_NOTFOUND) return false;
            check_mdbx(rc, "Failed key-value erase");
#           if MDBXC_SYNC_ENABLED
            table.record_op_from_views(txn, sync::ChangeOpType::Delete, k, {});
#           endif
            return true;
        }
        /// \endcond
