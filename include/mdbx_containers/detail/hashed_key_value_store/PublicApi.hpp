#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_HASHED_KEY_VALUE_STORE_PUBLIC_API_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_HASHED_KEY_VALUE_STORE_PUBLIC_API_HPP_INCLUDED

/// \file detail/hashed_key_value_store/PublicApi.hpp
/// \brief Internal CRTP implementation of HashedKeyValueStore public methods.

#include "AssignmentProxy.hpp"

namespace mdbxc {
namespace detail {

    // Some supported libmdbx versions treat zero flags as "use existing".
    // Never let a successful open silently change the record or index layout.
    inline void require_hashed_flags(unsigned actual, MDBX_db_flags_t requested) {
        if (actual != static_cast<unsigned>(requested & ~MDBX_CREATE))
            throw MdbxException("Incompatible hashed key-value table flags", MDBX_INCOMPATIBLE);
    }

    // Even an unsuccessful native open with conflicting flags may invalidate
    // another wrapper's live DBI handle. Inspect without binding first.
    inline void check_hashed_dbi(MDBX_txn* txn, const std::string& name, MDBX_db_flags_t requested) {
        const auto info = dbi_detail::lookup_named_dbi(txn, name);
        if (info.found) require_hashed_flags(info.flags, requested);
    }

    // Arm only once a native change has succeeded. A later exception
    // must not let even a caller-owned raw writer commit half a change.
    // Leave the handle and its locks with the caller for rollback.
    class HashedWriteGuard {
    public:
        explicit HashedWriteGuard(MDBX_txn* changed = nullptr) noexcept : m_changed(changed) {}
        HashedWriteGuard(const HashedWriteGuard&) = delete;
        HashedWriteGuard& operator=(const HashedWriteGuard&) = delete;
        void changed(MDBX_txn* txn) noexcept { m_changed = txn; }
        void finish() noexcept { m_changed = nullptr; }
        ~HashedWriteGuard() noexcept {
            if (!m_changed) return;
            const int rc = mdbx_txn_break(m_changed);
            assert(rc == MDBX_SUCCESS && "Expected the active local MDBX writer");
            (void)rc;
        }

    private:
        MDBX_txn* m_changed;
    };

    // Both layouts encode [u64 key length | key | value]. Validate
    // without overflowing size_t and before allocating a packed copy.
    inline std::size_t hashed_payload_size(
            const MDBX_env* env, MDBX_db_flags_t flags, std::size_t key, std::size_t value) {
        const std::size_t prefix = sizeof(std::uint64_t);
        const int limit = mdbx_env_get_maxvalsize_ex(env, flags);
        if (limit <= 0 || static_cast<std::size_t>(limit) < prefix ||
            key > static_cast<std::size_t>(limit) - prefix ||
            value > static_cast<std::size_t>(limit) - prefix - key)
            throw std::length_error("Packed hashed value exceeds the native MDBX limit");
        return prefix + key + value;
    }

    /// \brief Shared map operations inherited by both HashedKeyValueStore layouts.
    /// \tparam Derived Concrete store layout; use the store, not this base, to access a DBI.
    /// \tparam KeyT Original (unhashed) key type.
    /// \tparam ValueT Payload type, decoded independently of the hash.
    /// \details A null native handle reuses this thread's transaction on the
    /// connection or starts a short automatic transaction. Automatic writers
    /// commit on success and roll back on failure. A reader is never upgraded.
    /// Supplied handles are borrowed, must be active on this thread in this
    /// environment and remain the caller's responsibility. Managed guards
    /// must belong to this connection. Use a managed writer with Sync capture;
    /// hashed records themselves are not raw-replicated.
    ///
    /// Native errors throw MdbxException. Invalid managed guards throw
    /// std::invalid_argument. A size rejection throws std::length_error before
    /// changing the affected row. If any change in the same call has already
    /// succeeded, a subsequent failure prevents commit of the entire writer:
    /// roll it back, including any earlier work, before retrying.
    /// \thread_safety Not thread-safe. Use one store per worker and thread-owned transactions.
    template<class Derived, class KeyT, class ValueT>
    class HashedKeyValueStorePublicApi {
    public:
        /// \brief Original key and payload.
        typedef std::pair<KeyT, ValueT> value_type;

        /// \brief Deferred access to one key; the store must outlive the proxy.
        typedef HashedKeyValueStoreAssignmentProxy<Derived, KeyT, ValueT>
            AssignmentProxy;

        /// \brief Reconcile the entire store with the source, deleting absent keys.
        /// \tparam ContainerT Associative source template.
        /// \param container Desired contents; an empty source clears the store.
        /// \return Store after applying the changes in the current or automatic writer.
        template<template<class...> class ContainerT>
        Derived& operator=(const ContainerT<KeyT, ValueT>& container) {
            derived().reconcile(container);
            return derived();
        }

        /// \brief Reconcile the entire store, taking the last value for each repeated key.
        /// \param container Desired contents in application order.
        /// \return Store after applying the changes in the current or automatic writer.
        Derived& operator=(const std::vector<value_type>& container) {
            derived().reconcile(container);
            return derived();
        }

        /// \brief Read all records from one snapshot.
        /// \tparam ContainerT Associative template or std::vector of key-value pairs.
        /// \return Fresh owning container, using the destination's insertion rules.
        template<template<class...> class ContainerT = std::map>
        typename key_value_result_container<ContainerT, KeyT, ValueT>::type
        operator()() const {
            return derived().template retrieve_all<ContainerT>();
        }

        /// \brief Select a key without starting a transaction.
        /// \param key Original key copied into the proxy.
        /// \return Proxy borrowing this store. Assignment upserts; conversion reads
        ///         or inserts a default if still missing in the writer.
        /// \warning A miss requires write access. Use at() or try_get() for a pure read.
        AssignmentProxy operator[](const KeyT& key) {
            return AssignmentProxy(derived(), key);
        }

        /// \brief Emplace each record without first clearing the destination.
        /// \tparam ContainerT Associative destination template.
        /// \param container Destination; its insertion rules resolve existing keys.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        template<template<class...> class ContainerT>
        void load(ContainerT<KeyT, ValueT>& container,
                  MDBX_txn* txn = nullptr) const {
            const Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_load(container, t);
            }, TransactionMode::READ_ONLY, txn);
        }

        /// \brief Emplace each record without first clearing the destination.
        /// \tparam ContainerT Associative destination template.
        /// \param container Destination; its insertion rules resolve existing keys.
        /// \param txn Borrowed active reader or writer on this connection.
        template<template<class...> class ContainerT>
        void load(ContainerT<KeyT, ValueT>& container,
                  const Transaction& txn) const {
            load(container, derived().checked_read_txn(txn));
        }

        /// \brief Append copies in storage order, not original-key order.
        /// \param container Destination vector; existing elements are preserved.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        void load(std::vector<value_type>& container,
                  MDBX_txn* txn = nullptr) const {
            const Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_load(container, t);
            }, TransactionMode::READ_ONLY, txn);
        }

        /// \brief Append copies in storage order, not original-key order.
        /// \param container Destination vector; existing elements are preserved.
        /// \param txn Borrowed active reader or writer on this connection.
        void load(std::vector<value_type>& container,
                  const Transaction& txn) const {
            load(container, derived().checked_read_txn(txn));
        }

        /// \brief Read the full store from one snapshot.
        /// \tparam ContainerT Associative template or std::vector of key-value pairs.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        /// \return Fresh container of decoded keys and values.
        template<template<class...> class ContainerT = std::map>
        typename key_value_result_container<ContainerT, KeyT, ValueT>::type
        retrieve_all(MDBX_txn* txn = nullptr) const {
            typename key_value_result_container<ContainerT, KeyT, ValueT>::type
                container;
            load(container, txn);
            return container;
        }

        /// \brief Read the full store from one snapshot.
        /// \tparam ContainerT Associative template or std::vector of key-value pairs.
        /// \param txn Borrowed active reader or writer on this connection.
        /// \return Fresh container of decoded keys and values.
        template<template<class...> class ContainerT = std::map>
        typename key_value_result_container<ContainerT, KeyT, ValueT>::type
        retrieve_all(const Transaction& txn) const {
            return retrieve_all<ContainerT>(derived().checked_read_txn(txn));
        }

        /// \brief Upsert the source keys and retain all other records.
        /// \tparam ContainerT Associative source template.
        /// \param container Key-value pairs to add or replace.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        /// \warning After a partial failure, roll back the entire borrowed writer.
        template<template<class...> class ContainerT>
        void append(const ContainerT<KeyT, ValueT>& container,
                    MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_append(container, t);
            }, TransactionMode::WRITABLE, txn);
        }

        /// \brief Upsert the source keys and retain all other records.
        /// \tparam ContainerT Associative source template.
        /// \param container Key-value pairs to add or replace.
        /// \param txn Borrowed active writer on this connection.
        /// \warning After a partial failure, roll back the entire borrowed writer.
        template<template<class...> class ContainerT>
        void append(const ContainerT<KeyT, ValueT>& container,
                    const Transaction& txn) {
            append(container, derived().checked_write_txn(txn));
        }

        /// \brief Upsert in source order without deleting unrelated keys.
        /// \param container Input pairs; the last value for a repeated key wins.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        /// \warning After a partial failure, roll back the entire borrowed writer.
        void append(const std::vector<value_type>& container,
                    MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_append(container, t);
            }, TransactionMode::WRITABLE, txn);
        }

        /// \brief Upsert in source order without deleting unrelated keys.
        /// \param container Input pairs; the last value for a repeated key wins.
        /// \param txn Borrowed active writer on this connection.
        /// \warning After a partial failure, roll back the entire borrowed writer.
        void append(const std::vector<value_type>& container,
                    const Transaction& txn) {
            append(container, derived().checked_write_txn(txn));
        }

        /// \brief Upsert source keys and delete every key not in the source.
        /// \tparam ContainerT Associative source template.
        /// \param container Complete desired contents; empty input clears the store.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        /// \warning After a partial failure, roll back the entire borrowed writer.
        template<template<class...> class ContainerT>
        void reconcile(const ContainerT<KeyT, ValueT>& container,
                       MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_reconcile(container, t);
            }, TransactionMode::WRITABLE, txn);
        }

        /// \brief Upsert source keys and delete every key not in the source.
        /// \tparam ContainerT Associative source template.
        /// \param container Complete desired contents; empty input clears the store.
        /// \param txn Borrowed active writer on this connection.
        /// \warning After a partial failure, roll back the entire borrowed writer.
        template<template<class...> class ContainerT>
        void reconcile(const ContainerT<KeyT, ValueT>& container,
                       const Transaction& txn) {
            reconcile(container, derived().checked_write_txn(txn));
        }

        /// \brief Replace the store contents in source order.
        /// \param container Desired rows; last value wins and omitted keys are removed.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        /// \warning After a partial failure, roll back the entire borrowed writer.
        void reconcile(const std::vector<value_type>& container,
                       MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_reconcile(container, t);
            }, TransactionMode::WRITABLE, txn);
        }

        /// \brief Replace the store contents in source order.
        /// \param container Desired rows; last value wins and omitted keys are removed.
        /// \param txn Borrowed active writer on this connection.
        /// \warning After a partial failure, roll back the entire borrowed writer.
        void reconcile(const std::vector<value_type>& container,
                       const Transaction& txn) {
            reconcile(container, derived().checked_write_txn(txn));
        }

        /// \brief Insert only if the original key is absent.
        /// \param key Original key to modify.
        /// \param value Payload to store on insertion.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        /// \return True on insertion; false leaves the existing value intact.
        bool insert(const KeyT& key, const ValueT& value,
                    MDBX_txn* txn = nullptr) {
            bool res = false;
            Derived& self = derived();
            self.with_transaction([&self, &key, &value, &res](MDBX_txn* t) {
                res = self.db_insert_if_absent(key, value, t);
            }, TransactionMode::WRITABLE, txn);
            return res;
        }

        /// \brief Insert only if the original key is absent.
        /// \param key Original key to modify.
        /// \param value Payload to store on insertion.
        /// \param txn Borrowed active writer on this connection.
        /// \return True on insertion; false leaves the existing value intact.
        bool insert(const KeyT& key, const ValueT& value,
                    const Transaction& txn) {
            return insert(key, value, derived().checked_write_txn(txn));
        }

        /// \brief Insert a pair without replacing an existing value.
        /// \param pair Original key and payload.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        /// \return True if a new record was added.
        bool insert(const value_type& pair, MDBX_txn* txn = nullptr) {
            return insert(pair.first, pair.second, txn);
        }

        /// \brief Insert a pair without replacing an existing value.
        /// \param pair Original key and payload.
        /// \param txn Borrowed active writer on this connection.
        /// \return True if a new record was added.
        bool insert(const value_type& pair, const Transaction& txn) {
            return insert(pair, derived().checked_write_txn(txn));
        }

        /// \brief Set the value regardless of whether the key exists.
        /// \param key Original key to modify.
        /// \param value Payload to store.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        void insert_or_assign(const KeyT& key, const ValueT& value,
                              MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &key, &value](MDBX_txn* t) {
                self.db_insert_or_assign(key, value, t);
            }, TransactionMode::WRITABLE, txn);
        }

        /// \brief Set the value regardless of whether the key exists.
        /// \param key Original key to modify.
        /// \param value Payload to store.
        /// \param txn Borrowed active writer on this connection.
        void insert_or_assign(const KeyT& key, const ValueT& value,
                              const Transaction& txn) {
            insert_or_assign(key, value, derived().checked_write_txn(txn));
        }

        /// \brief Upsert a key-value pair, retaining other keys in the same bucket.
        /// \param pair Original key and payload.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        void insert_or_assign(const value_type& pair,
                              MDBX_txn* txn = nullptr) {
            insert_or_assign(pair.first, pair.second, txn);
        }

        /// \brief Upsert a key-value pair, retaining other keys in the same bucket.
        /// \param pair Original key and payload.
        /// \param txn Borrowed active writer on this connection.
        void insert_or_assign(const value_type& pair,
                              const Transaction& txn) {
            insert_or_assign(pair, derived().checked_write_txn(txn));
        }

        /// \brief Read one value without creating a missing record.
        /// \param key Original key to match.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        /// \return Decoded value, independent of the snapshot.
        /// \throws std::out_of_range If the original key is absent.
        ValueT at(const KeyT& key, MDBX_txn* txn = nullptr) const {
            ValueT value;
            const Derived& self = derived();
            self.with_transaction([&self, &key, &value](MDBX_txn* t) {
                if (!self.db_get(key, value, t)) {
                    throw std::out_of_range("Key not found in hashed key-value store");
                }
            }, TransactionMode::READ_ONLY, txn);
            return value;
        }

        /// \brief Read one value without creating a missing record.
        /// \param key Original key to match.
        /// \param txn Borrowed active reader or writer on this connection.
        /// \return Decoded value, independent of the snapshot.
        /// \throws std::out_of_range If the original key is absent.
        ValueT at(const KeyT& key, const Transaction& txn) const {
            return at(key, derived().checked_read_txn(txn));
        }

        /// \brief Read a record without inserting on a miss.
        /// \param key Original key to match.
        /// \param out Destination, unchanged on a miss.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        /// \return True if a value was found and assigned.
        bool try_get(const KeyT& key, ValueT& out,
                     MDBX_txn* txn = nullptr) const {
            bool res = false;
            const Derived& self = derived();
            self.with_transaction([&self, &key, &out, &res](MDBX_txn* t) {
                res = self.db_get(key, out, t);
            }, TransactionMode::READ_ONLY, txn);
            return res;
        }

        /// \brief Read a record without inserting on a miss.
        /// \param key Original key to match.
        /// \param out Destination, unchanged on a miss.
        /// \param txn Borrowed active reader or writer on this connection.
        /// \return True if a value was found and assigned.
        bool try_get(const KeyT& key, ValueT& out,
                     const Transaction& txn) const {
            return try_get(key, out, derived().checked_read_txn(txn));
        }

#if __cplusplus >= 201703L
        /// \brief Look up a value without insertion (C++17).
        /// \param key Original key to match.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        /// \return Decoded value, or std::nullopt if absent.
        std::optional<ValueT> find(const KeyT& key,
                                   MDBX_txn* txn = nullptr) const {
            std::optional<ValueT> result;
            const Derived& self = derived();
            self.with_transaction([&self, &key, &result](MDBX_txn* t) {
                ValueT value;
                if (self.db_get(key, value, t)) {
                    result = std::move(value);
                }
            }, TransactionMode::READ_ONLY, txn);
            return result;
        }

        /// \brief Look up a value without insertion (C++17).
        /// \param key Original key to match.
        /// \param txn Borrowed active reader or writer on this connection.
        /// \return Decoded value, or std::nullopt if absent.
        std::optional<ValueT> find(const KeyT& key,
                                   const Transaction& txn) const {
            return find(key, derived().checked_read_txn(txn));
        }
#else
        /// \brief Look up a value without insertion (before C++17).
        /// \param key Original key to match.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        /// \return Presence flag and decoded value; a miss supplies a default value.
        std::pair<bool, ValueT> find(const KeyT& key,
                                     MDBX_txn* txn = nullptr) const {
            return find_compat(key, txn);
        }

        /// \brief Look up a value without insertion (before C++17).
        /// \param key Original key to match.
        /// \param txn Borrowed active reader or writer on this connection.
        /// \return Presence flag and decoded value; a miss supplies a default value.
        std::pair<bool, ValueT> find(const KeyT& key,
                                     const Transaction& txn) const {
            return find_compat(key, derived().checked_read_txn(txn));
        }
#endif

        /// \brief Look up a key using the same result type in C++11 and C++17.
        /// \param key Original key to match.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        /// \return Presence flag and decoded value, or false and a default value.
        std::pair<bool, ValueT> find_compat(const KeyT& key,
                                            MDBX_txn* txn = nullptr) const {
            std::pair<bool, ValueT> result(false, ValueT());
            const Derived& self = derived();
            self.with_transaction([&self, &key, &result](MDBX_txn* t) {
                if (self.db_get(key, result.second, t)) {
                    result.first = true;
                }
            }, TransactionMode::READ_ONLY, txn);
            return result;
        }

        /// \brief Look up a key using the same result type in C++11 and C++17.
        /// \param key Original key to match.
        /// \param txn Borrowed active reader or writer on this connection.
        /// \return Presence flag and decoded value, or false and a default value.
        std::pair<bool, ValueT> find_compat(const KeyT& key,
                                            const Transaction& txn) const {
            return find_compat(key, derived().checked_read_txn(txn));
        }

        /// \brief Check the original key bytes without decoding a payload.
        /// \param key Original key to match.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        /// \return True on an exact match; a hash collision alone is not a match.
        bool contains(const KeyT& key, MDBX_txn* txn = nullptr) const {
            bool res = false;
            const Derived& self = derived();
            self.with_transaction([&self, &key, &res](MDBX_txn* t) {
                res = self.db_contains(key, t);
            }, TransactionMode::READ_ONLY, txn);
            return res;
        }

        /// \brief Check the original key bytes without decoding a payload.
        /// \param key Original key to match.
        /// \param txn Borrowed active reader or writer on this connection.
        /// \return True on an exact match; a hash collision alone is not a match.
        bool contains(const KeyT& key, const Transaction& txn) const {
            return contains(key, derived().checked_read_txn(txn));
        }

        /// \brief Count stored records without scanning the payloads.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        /// \return Number of records, not the number of hash buckets.
        std::size_t count(MDBX_txn* txn = nullptr) const {
            std::size_t res = 0;
            const Derived& self = derived();
            self.with_transaction([&self, &res](MDBX_txn* t) {
                res = self.db_count(t);
            }, TransactionMode::READ_ONLY, txn);
            return res;
        }

        /// \brief Count stored records without scanning the payloads.
        /// \param txn Borrowed active reader or writer on this connection.
        /// \return Number of records, not the number of hash buckets.
        std::size_t count(const Transaction& txn) const {
            return count(derived().checked_read_txn(txn));
        }

        /// \brief Test whether this snapshot has any records.
        /// \param txn Borrowed native snapshot, or null for current or automatic access.
        /// \return True if the record count is zero.
        bool empty(MDBX_txn* txn = nullptr) const {
            return count(txn) == 0;
        }

        /// \brief Test whether this snapshot has any records.
        /// \param txn Borrowed active reader or writer on this connection.
        /// \return True if the record count is zero.
        bool empty(const Transaction& txn) const {
            return empty(derived().checked_read_txn(txn));
        }

        /// \brief Remove only the matching original key from its bucket.
        /// \param key Original key to modify.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        /// \return True on deletion; false if absent.
        bool erase(const KeyT& key, MDBX_txn* txn = nullptr) {
            bool res = false;
            Derived& self = derived();
            self.with_transaction([&self, &key, &res](MDBX_txn* t) {
                res = self.db_erase(key, t);
            }, TransactionMode::WRITABLE, txn);
            return res;
        }

        /// \brief Remove only the matching original key from its bucket.
        /// \param key Original key to modify.
        /// \param txn Borrowed active writer on this connection.
        /// \return True on deletion; false if absent.
        bool erase(const KeyT& key, const Transaction& txn) {
            return erase(key, derived().checked_write_txn(txn));
        }

        /// \brief Remove all records and index entries, keeping the DBIs open.
        /// \param txn Borrowed native writer, or null for current or automatic access.
        void clear(MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self](MDBX_txn* t) {
                self.db_clear(t);
            }, TransactionMode::WRITABLE, txn);
        }

        /// \brief Remove all records and index entries, keeping the DBIs open.
        /// \param txn Borrowed active writer on this connection.
        void clear(const Transaction& txn) {
            clear(derived().checked_write_txn(txn));
        }

    protected:
        template<class ContainerT>
        void db_append(const ContainerT& container, MDBX_txn* txn) {
            HashedWriteGuard guard;
            for (const auto& entry : container) {
                derived().db_insert_or_assign(entry.first, entry.second, txn);
                guard.changed(txn);
            }
            guard.finish();
        }

        Derived& derived() {
            return static_cast<Derived&>(*this);
        }

        const Derived& derived() const {
            return static_cast<const Derived&>(*this);
        }
    };

} // namespace detail
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_HASHED_KEY_VALUE_STORE_PUBLIC_API_HPP_INCLUDED
