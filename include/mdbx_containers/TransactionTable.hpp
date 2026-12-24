#pragma once
#ifndef MDBX_CONTAINERS_HEADER_TRANSACTION_TABLE_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_TRANSACTION_TABLE_HPP_INCLUDED

/// \file TransactionTable.hpp
/// \brief Strict single-value DBI binding for an existing managed transaction.

#include "common.hpp"

namespace mdbxc {

    /// \brief Physical order for an application-owned table. No custom comparators.
    enum class TableKeyOrder { Bytewise, UInt64 };
    enum class TableOpenMode { Existing, CreateOnly };

    /// \brief Single-activation access to physical bytes, never an implicit transaction.
    /// \details Existing data must have been written in the declared order. MDBX
    /// does not persist comparator identity. Never close/rebind handles, rename
    /// tables, or install native comparators behind this Connection.
    /// \warning Callback views expire on return. No retention, reentry,
    /// mutation, moving or ending the transaction while a view is borrowed.
    class TransactionTable final : private BaseTable {
    public:
        TransactionTable() = default;

        /// \brief Invalidate any previous binding, then bind only the caller's activation.
        TableOpenStatus open(std::shared_ptr<Connection> connection, const std::string& name,
                             TableOpenMode mode, const Transaction& txn,
                             TableKeyOrder order = TableKeyOrder::Bytewise);

        /// \brief Read the current physical entry count, including own writes.
        std::uint64_t count(const Transaction& txn) const;

        /// \brief Charge the stored key and value before exposing the value. False stops.
        template<class Visitor>
        ReadStatus with_value_view(MappedBytes key, ReadBudget& budget, Visitor&& visitor,
                                   const Transaction& txn) const {
            if (!active(txn)) return ReadStatus::InvalidTransaction;
            if (!admit_key(key, budget)) return ReadStatus::LimitExceeded;
            std::uint64_t aligned;
            MDBX_val k = prepare_key(key, aligned), v{};
            if (!budget.probe()) return ReadStatus::LimitExceeded;
            const int rc = mdbx_get_ex(txn.handle(), m_dbi, &k, &v, nullptr);
            if (rc == MDBX_NOTFOUND) return ReadStatus::NotFound;
            check_mdbx(rc, "TransactionTable point lookup");
            if (!budget.admit(k.iov_len, v.iov_len)) return ReadStatus::LimitExceeded;
            detail::BoundedReadScope scope;
            const bool more = visitor(view(v));
            if (!txn.is_active(m_activation)) return ReadStatus::InvalidTransaction;
            return more ? ReadStatus::Complete : ReadStatus::Stopped;
        }

        /// \brief Read a native uint64_t key in the UInt64 profile.
        template<class Visitor>
        ReadStatus with_value_view(std::uint64_t key, ReadBudget& budget, Visitor&& visitor,
                                   const Transaction& txn) const {
            if (!active(txn)) return ReadStatus::InvalidTransaction;
            if (m_order != TableKeyOrder::UInt64) return ReadStatus::IncompatibleTable;
            const MappedBytes bytes{reinterpret_cast<const unsigned char*>(&key), sizeof(key)};
            return with_value_view(bytes, budget, visitor, txn);
        }

        /// \brief Seek to the first or last prefix match. Empty prefix visits the whole DBI.
        template<class Visitor>
        ReadStatus for_each_prefix_view(MappedBytes prefix, ReadBudget& budget, Visitor&& visitor,
                                        const Transaction& txn, bool reverse = false) const {
            if (!active(txn)) return ReadStatus::InvalidTransaction;
            if (m_order != TableKeyOrder::Bytewise) return ReadStatus::IncompatibleTable;
            if (!admit_key(prefix, budget)) return ReadStatus::LimitExceeded;
            MDBX_val start = input(prefix);
            MDBX_cursor_op op = prefix.size ? MDBX_SET_RANGE : MDBX_FIRST;
            std::vector<unsigned char> end;
            if (reverse) {
                std::size_t n = prefix.size;
                while (n && prefix.data[n - 1] == 0xff) --n;
                if (!n) {
                    op = MDBX_LAST;
                } else {
                    end.assign(prefix.data, prefix.data + n);
                    ++end.back();
                    start = MDBX_val{end.data(), n};
                    op = MDBX_TO_KEY_LESSER_THAN;
                }
            }
            return scan(start, op, prefix, budget, visitor, txn, reverse);
        }

        /// \brief Seek >= or <= from. Exclusive changes the bound to > or < respectively.
        template<class Visitor>
        ReadStatus for_each_from_view(MappedBytes from, ReadBudget& budget, Visitor&& visitor,
                                      const Transaction& txn, bool reverse = false,
                                      bool exclusive = false) const {
            if (!active(txn)) return ReadStatus::InvalidTransaction;
            if (!admit_key(from, budget)) return ReadStatus::LimitExceeded;
            std::uint64_t aligned;
            const auto start = prepare_key(from, aligned);
            const auto op = reverse ?
                (exclusive ? MDBX_TO_KEY_LESSER_THAN : MDBX_TO_KEY_LESSER_OR_EQUAL) :
                (exclusive ? MDBX_SET_UPPERBOUND : MDBX_SET_RANGE);
            return scan(start, op, MappedBytes{}, budget, visitor, txn, reverse);
        }

        /// \brief Insert only. Returns false if the key already exists.
        bool insert(MappedBytes key, MappedBytes value, const Transaction& txn) const {
            return put(key, value, MDBX_NOOVERWRITE, txn);
        }

        /// \brief Replace only. Returns false if the key does not exist.
        bool update(MappedBytes key, MappedBytes value, const Transaction& txn) const {
            return put(key, value, MDBX_CURRENT, txn);
        }

        /// \brief Store or replace. A storage failure throws.
        bool upsert(MappedBytes key, MappedBytes value, const Transaction& txn) const {
            return put(key, value, MDBX_UPSERT, txn);
        }

        /// \brief Delete one key. Returns false if missing.
        bool erase(MappedBytes key, const Transaction& txn) const;

    private:
        TransactionActivationId m_activation = TransactionActivationId::Inactive;
        TableKeyOrder m_order = TableKeyOrder::Bytewise;
        std::size_t m_max_key = 0;

        bool active(const Transaction& txn) const;
        void require_write(const Transaction& txn) const;
        static MDBX_val input(MappedBytes bytes);
        static MappedBytes view(const MDBX_val& v);
        MDBX_val prepare_key(MappedBytes bytes, std::uint64_t& aligned) const;
        bool admit_key(MappedBytes bytes, ReadBudget& budget) const;
        bool put(MappedBytes key, MappedBytes value, MDBX_put_flags_t flags,
                 const Transaction& txn) const;

        template<class Visitor>
        ReadStatus scan(MDBX_val key, MDBX_cursor_op op, MappedBytes prefix,
                        ReadBudget& budget, Visitor& visitor, const Transaction& txn, bool reverse) const {
            detail::BoundedReadScope scope;
            CursorGuard cursor;
            check_mdbx(mdbx_cursor_open(txn.handle(), m_dbi, cursor.out()), "TransactionTable cursor open");
            MDBX_val value{};
            for (;;) {
                if (!budget.probe()) return ReadStatus::LimitExceeded;
                const int rc = mdbx_cursor_get(cursor.get(), &key, &value, op);
                if (rc == MDBX_NOTFOUND) return ReadStatus::Complete;
                check_mdbx(rc, "TransactionTable cursor seek");
                if (prefix.size && (key.iov_len < prefix.size ||
                    std::memcmp(key.iov_base, prefix.data, prefix.size) != 0)) return ReadStatus::Complete;
                if (!budget.admit(key.iov_len, value.iov_len)) return ReadStatus::LimitExceeded;
                const bool more = visitor(view(key), view(value));
                if (!txn.is_active(m_activation)) return ReadStatus::InvalidTransaction;
                if (!more) return ReadStatus::Stopped;
                op = reverse ? MDBX_PREV : MDBX_NEXT;
            }
        }
    };

} // namespace mdbxc

#include "detail/TransactionTable.ipp"

#endif // MDBX_CONTAINERS_HEADER_TRANSACTION_TABLE_HPP_INCLUDED
