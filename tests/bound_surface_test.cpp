#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/TableSequence.hpp>

int main() {
    using Map = mdbxc::KeyValueTable<std::string, std::string>;
    using Conn = std::shared_ptr<mdbxc::Connection>;
    using Tx = mdbxc::Transaction;
    static_assert(std::is_same<void, decltype(Map::create_only(std::declval<Conn>(), "x",
                                std::declval<Tx&>()))>::value, "Provisional DBI does not escape");
    static_assert(std::is_same<Map, decltype(Map::open_existing(std::declval<Conn>(), "x",
                                std::declval<const Tx&>()))>::value, "Returns an ordinary map");
    static_assert(std::is_constructible<mdbxc::TableSequence, Map&>::value,
                  "Sequence may use the committed map");
    auto native = &mdbxc::Connection::inspect_table;
    auto typed = &mdbxc::Connection::inspect_table_for<std::uint64_t>;
    return native && typed ? 0 : 1;
}
