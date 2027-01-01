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

    template<class Derived, class KeyT, class ValueT>
    class HashedKeyValueStorePublicApi {
    public:
        typedef std::pair<KeyT, ValueT> value_type;
        typedef HashedKeyValueStoreAssignmentProxy<Derived, KeyT, ValueT>
            AssignmentProxy;

        template<template<class...> class ContainerT>
        Derived& operator=(const ContainerT<KeyT, ValueT>& container) {
            derived().reconcile(container);
            return derived();
        }

        Derived& operator=(const std::vector<value_type>& container) {
            derived().reconcile(container);
            return derived();
        }

        template<template<class...> class ContainerT = std::map>
        typename key_value_result_container<ContainerT, KeyT, ValueT>::type
        operator()() const {
            return derived().template retrieve_all<ContainerT>();
        }

        AssignmentProxy operator[](const KeyT& key) {
            return AssignmentProxy(derived(), key);
        }

        template<template<class...> class ContainerT>
        void load(ContainerT<KeyT, ValueT>& container,
                  MDBX_txn* txn = nullptr) const {
            const Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_load(container, t);
            }, TransactionMode::READ_ONLY, txn);
        }

        template<template<class...> class ContainerT>
        void load(ContainerT<KeyT, ValueT>& container,
                  const Transaction& txn) const {
            load(container, derived().checked_read_txn(txn));
        }

        void load(std::vector<value_type>& container,
                  MDBX_txn* txn = nullptr) const {
            const Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_load(container, t);
            }, TransactionMode::READ_ONLY, txn);
        }

        void load(std::vector<value_type>& container,
                  const Transaction& txn) const {
            load(container, derived().checked_read_txn(txn));
        }

        template<template<class...> class ContainerT = std::map>
        typename key_value_result_container<ContainerT, KeyT, ValueT>::type
        retrieve_all(MDBX_txn* txn = nullptr) const {
            typename key_value_result_container<ContainerT, KeyT, ValueT>::type
                container;
            load(container, txn);
            return container;
        }

        template<template<class...> class ContainerT = std::map>
        typename key_value_result_container<ContainerT, KeyT, ValueT>::type
        retrieve_all(const Transaction& txn) const {
            return retrieve_all<ContainerT>(derived().checked_read_txn(txn));
        }

        template<template<class...> class ContainerT>
        void append(const ContainerT<KeyT, ValueT>& container,
                    MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_append(container, t);
            }, TransactionMode::WRITABLE, txn);
        }

        template<template<class...> class ContainerT>
        void append(const ContainerT<KeyT, ValueT>& container,
                    const Transaction& txn) {
            append(container, derived().checked_write_txn(txn));
        }

        void append(const std::vector<value_type>& container,
                    MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_append(container, t);
            }, TransactionMode::WRITABLE, txn);
        }

        void append(const std::vector<value_type>& container,
                    const Transaction& txn) {
            append(container, derived().checked_write_txn(txn));
        }

        template<template<class...> class ContainerT>
        void reconcile(const ContainerT<KeyT, ValueT>& container,
                       MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_reconcile(container, t);
            }, TransactionMode::WRITABLE, txn);
        }

        template<template<class...> class ContainerT>
        void reconcile(const ContainerT<KeyT, ValueT>& container,
                       const Transaction& txn) {
            reconcile(container, derived().checked_write_txn(txn));
        }

        void reconcile(const std::vector<value_type>& container,
                       MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &container](MDBX_txn* t) {
                self.db_reconcile(container, t);
            }, TransactionMode::WRITABLE, txn);
        }

        void reconcile(const std::vector<value_type>& container,
                       const Transaction& txn) {
            reconcile(container, derived().checked_write_txn(txn));
        }

        bool insert(const KeyT& key, const ValueT& value,
                    MDBX_txn* txn = nullptr) {
            bool res = false;
            Derived& self = derived();
            self.with_transaction([&self, &key, &value, &res](MDBX_txn* t) {
                res = self.db_insert_if_absent(key, value, t);
            }, TransactionMode::WRITABLE, txn);
            return res;
        }

        bool insert(const KeyT& key, const ValueT& value,
                    const Transaction& txn) {
            return insert(key, value, derived().checked_write_txn(txn));
        }

        bool insert(const value_type& pair, MDBX_txn* txn = nullptr) {
            return insert(pair.first, pair.second, txn);
        }

        bool insert(const value_type& pair, const Transaction& txn) {
            return insert(pair, derived().checked_write_txn(txn));
        }

        void insert_or_assign(const KeyT& key, const ValueT& value,
                              MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self, &key, &value](MDBX_txn* t) {
                self.db_insert_or_assign(key, value, t);
            }, TransactionMode::WRITABLE, txn);
        }

        void insert_or_assign(const KeyT& key, const ValueT& value,
                              const Transaction& txn) {
            insert_or_assign(key, value, derived().checked_write_txn(txn));
        }

        void insert_or_assign(const value_type& pair,
                              MDBX_txn* txn = nullptr) {
            insert_or_assign(pair.first, pair.second, txn);
        }

        void insert_or_assign(const value_type& pair,
                              const Transaction& txn) {
            insert_or_assign(pair, derived().checked_write_txn(txn));
        }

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

        ValueT at(const KeyT& key, const Transaction& txn) const {
            return at(key, derived().checked_read_txn(txn));
        }

        bool try_get(const KeyT& key, ValueT& out,
                     MDBX_txn* txn = nullptr) const {
            bool res = false;
            const Derived& self = derived();
            self.with_transaction([&self, &key, &out, &res](MDBX_txn* t) {
                res = self.db_get(key, out, t);
            }, TransactionMode::READ_ONLY, txn);
            return res;
        }

        bool try_get(const KeyT& key, ValueT& out,
                     const Transaction& txn) const {
            return try_get(key, out, derived().checked_read_txn(txn));
        }

#if __cplusplus >= 201703L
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

        std::optional<ValueT> find(const KeyT& key,
                                   const Transaction& txn) const {
            return find(key, derived().checked_read_txn(txn));
        }
#else
        std::pair<bool, ValueT> find(const KeyT& key,
                                     MDBX_txn* txn = nullptr) const {
            return find_compat(key, txn);
        }

        std::pair<bool, ValueT> find(const KeyT& key,
                                     const Transaction& txn) const {
            return find_compat(key, derived().checked_read_txn(txn));
        }
#endif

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

        std::pair<bool, ValueT> find_compat(const KeyT& key,
                                            const Transaction& txn) const {
            return find_compat(key, derived().checked_read_txn(txn));
        }

        bool contains(const KeyT& key, MDBX_txn* txn = nullptr) const {
            bool res = false;
            const Derived& self = derived();
            self.with_transaction([&self, &key, &res](MDBX_txn* t) {
                res = self.db_contains(key, t);
            }, TransactionMode::READ_ONLY, txn);
            return res;
        }

        bool contains(const KeyT& key, const Transaction& txn) const {
            return contains(key, derived().checked_read_txn(txn));
        }

        std::size_t count(MDBX_txn* txn = nullptr) const {
            std::size_t res = 0;
            const Derived& self = derived();
            self.with_transaction([&self, &res](MDBX_txn* t) {
                res = self.db_count(t);
            }, TransactionMode::READ_ONLY, txn);
            return res;
        }

        std::size_t count(const Transaction& txn) const {
            return count(derived().checked_read_txn(txn));
        }

        bool empty(MDBX_txn* txn = nullptr) const {
            return count(txn) == 0;
        }

        bool empty(const Transaction& txn) const {
            return empty(derived().checked_read_txn(txn));
        }

        bool erase(const KeyT& key, MDBX_txn* txn = nullptr) {
            bool res = false;
            Derived& self = derived();
            self.with_transaction([&self, &key, &res](MDBX_txn* t) {
                res = self.db_erase(key, t);
            }, TransactionMode::WRITABLE, txn);
            return res;
        }

        bool erase(const KeyT& key, const Transaction& txn) {
            return erase(key, derived().checked_write_txn(txn));
        }

        void clear(MDBX_txn* txn = nullptr) {
            Derived& self = derived();
            self.with_transaction([&self](MDBX_txn* t) {
                self.db_clear(t);
            }, TransactionMode::WRITABLE, txn);
        }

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
