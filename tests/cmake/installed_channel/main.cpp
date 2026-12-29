#include <mdbx_containers/KeyValueTable.hpp>

#include <iostream>

int main() {
    std::cout << "libmdbx " << mdbx_version.major << "." << mdbx_version.minor
              << "." << mdbx_version.patch << ", C++ " << __cplusplus << "\n";
    mdbxc::Config config;
    config.pathname = "channel.mdbx";
    using Map = mdbxc::KeyValueTable<std::string, std::string>;
    {
        Map table(config, "records");
        table.insert_or_assign("check", "stored");
    }
    config.read_only = true;
    Map reopened(config, "records", MDBX_DB_DEFAULTS);
    return reopened.at("check") == "stored" ? 0 : 1;
}
