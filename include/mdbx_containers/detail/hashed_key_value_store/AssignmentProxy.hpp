#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_HASHED_KEY_VALUE_STORE_ASSIGNMENT_PROXY_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_HASHED_KEY_VALUE_STORE_ASSIGNMENT_PROXY_HPP_INCLUDED

/// \file detail/hashed_key_value_store/AssignmentProxy.hpp
/// \brief Internal proxy used by HashedKeyValueStore::operator[].

#include <utility>

#if __cplusplus >= 201703L
#include <optional>
#endif

namespace mdbxc {
namespace detail {

    /// \brief Deferred read-or-insert and assignment for a hashed store.
    /// \tparam Derived Concrete store layout.
    /// \tparam KeyT Original (unhashed) key type.
    /// \tparam ValueT Stored value type.
    /// \thread_safety Not thread-safe. Use on the store's thread.
    /// \warning A proxy owns its key but borrows its store. It does not pin a transaction.
    template<class Derived, class KeyT, class ValueT>
    class HashedKeyValueStoreAssignmentProxy {
    public:
        /// \brief Bind an original key without reading or writing a record.
        /// \param store Live store, required until the proxy's last use.
        /// \param key Key to retain in the proxy.
        HashedKeyValueStoreAssignmentProxy(Derived& store, KeyT key)
            : m_store(store), m_key(std::move(key)) {}

        /// \brief Upsert directly, without first inserting a default.
        /// \param value Replacement for the selected key.
        /// \return This proxy, valid only for its own lifetime.
        /// \throws std::length_error If the packed record or new index entry is too large.
        HashedKeyValueStoreAssignmentProxy& operator=(const ValueT& value) {
            m_store.insert_or_assign(m_key, value);
            return *this;
        }

        /// \brief Read the current value or insert a default if still absent in the writer.
        /// \return Existing value (including a concurrent insertion) or the new default.
        /// \throws MdbxException If the required read or write fails.
        /// \warning A miss needs write access. A borrowed reader is never upgraded.
        operator ValueT() const {
            return MapProxyAccess::read_or_insert_default(m_store, m_key);
        }

    private:
        Derived& m_store;
        KeyT m_key;
    };

} // namespace detail
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_HASHED_KEY_VALUE_STORE_ASSIGNMENT_PROXY_HPP_INCLUDED
