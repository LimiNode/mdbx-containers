#include <mdbx_containers.hpp>
#include "example_databases.hpp"
#include <cstdint>
#include <iostream>
#include <map>
#include <string>

int main() {
    using namespace mdbxc;

    // Both files belong to this run. Close both handles before cleanup.
    example::Databases files;
    const auto& db_path = files.first();
    const auto& backup_path = files.second();

    {
        Config cfg;
        cfg.pathname = db_path;
        cfg.max_dbs = 8;
        cfg.no_subdir = true;

        auto conn = Connection::create(cfg);
        KeyValueTable<int, std::string> kv(conn, "kv_demo");
        for (int i = 0; i < 100; ++i) {
            kv.insert_or_assign(i, "value_" + std::to_string(i));
        }
        conn->sync_to_disk();

        BackupOptions opt;
        opt.mode = BackupMode::Compact;
        conn->backup_to(backup_path, opt);

        std::cout << "backup created: " << backup_path << std::endl;
    }

    {
        Config cfg;
        cfg.pathname = backup_path;
        cfg.read_only = true;
        cfg.no_subdir = true;

        auto conn = Connection::create(cfg);
        KeyValueTable<int, std::string> kv(conn, "kv_demo");
        std::map<int, std::string> data = kv.retrieve_all();
        std::cout << "verified " << data.size() << " records in backup" << std::endl;
        if (data.size() != 100u) return 1;
        for (int i = 0; i < 100; ++i)
            if (data.at(i) != "value_" + std::to_string(i)) return 2;
    }

    return 0;
}
