/// \file checked_map_attach.cpp
/// \brief Explicit creation and verified attachment of a single map.
/// \details Use a disposable path. Passing "init" is an explicit request
/// to initialize empty storage, never a fallback for an attach error.
#include <mdbx_containers/KeyValueTable.hpp>

#include <cstdint>
#include <exception>
#include <iostream>
#include <string>

int main(int argc, char** argv) {
    if (argc != 3 || (std::string(argv[1]) != "init" && std::string(argv[1]) != "read")) {
        std::cerr << "Usage: checked_map_attach init|read PATH\n";
        return 2;
    }
    using Orders = mdbxc::KeyValueTable<std::int32_t, std::uint32_t>;
    mdbxc::Config config;
    config.pathname = argv[2];
    config.max_dbs = 2; // MXCT and orders.
    try {
        if (std::string(argv[1]) == "init") {
            auto initial = config;
            initial.storage_mode = mdbxc::StorageMode::InitializeEmpty;
            auto connection = mdbxc::Connection::create(initial);
            auto write = connection->transaction();
            Orders::create_only(connection, "orders", write, {{42, 100}});
            write.commit();
        }
        config.read_only = true;
        const auto orders = Orders::open_checked_existing(config, "orders");
        std::cout << "Order 42: " << orders.at(42) << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
