#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_MAP_PROXY_ACCESS_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_MAP_PROXY_ACCESS_HPP_INCLUDED

namespace mdbxc {
namespace detail {

    // Both map families keep the read-only fast path, including on an
    // existing reader. A miss does not establish absence in a later writer.
    struct MapProxyAccess {
        template<class Map, class Key>
        static typename Map::value_type::second_type read_or_insert_default(Map& table, const Key& key) {
            typename Map::value_type::second_type value{};
            if (table.try_get(key, value, nullptr)) return value;
            table.with_transaction([&table, &key, &value](MDBX_txn* txn) {
                if (table.db_get(key, value, txn)) return;
                // Never report a default that lost the insert-if-absent check.
                if (!table.db_insert_if_absent(key, value, txn) && !table.db_get(key, value, txn))
                    throw std::logic_error("Key disappeared during default insertion");
            }, TransactionMode::WRITABLE);
            return value;
        }
    };

} // namespace detail
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_MAP_PROXY_ACCESS_HPP_INCLUDED
