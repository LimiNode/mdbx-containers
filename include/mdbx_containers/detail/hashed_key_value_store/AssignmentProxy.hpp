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

    template<class Derived, class KeyT, class ValueT>
    class HashedKeyValueStoreAssignmentProxy {
    public:
        HashedKeyValueStoreAssignmentProxy(Derived& store, KeyT key)
            : m_store(store), m_key(std::move(key)) {}

        HashedKeyValueStoreAssignmentProxy& operator=(const ValueT& value) {
            m_store.insert_or_assign(m_key, value);
            return *this;
        }

        /// \brief Read the current value or insert a default if still absent in the writer.
        /// \return Existing value (including a concurrent insertion) or the new default.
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
