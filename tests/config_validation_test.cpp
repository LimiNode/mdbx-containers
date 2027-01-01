#include <mdbx_containers/KeyValueTable.hpp>
#include "test_assert.hpp"
#include <fstream>
#include <limits>
#include <string>

namespace {

using mdbxc::Config;
using mdbxc::Connection;
using mdbxc::StorageMode;

void refused(const Config& cfg, int code = MDBX_EINVAL) {
    MDBXC_TEST_ASSERT(!cfg.validate());
    Connection connection;
    connection.configure(cfg);
    try {
        connection.connect();
    } catch (const mdbxc::MdbxException& error) {
        MDBXC_TEST_ASSERT(error.error_code() == code);
        MDBXC_TEST_ASSERT(!connection.is_connected());
        return;
    }
    throw std::runtime_error("Invalid configuration opened");
}

void geometry() {
    Config cfg;
    refused(cfg);
    cfg.pathname = "invalid.mdbx";
    for (auto field : {&Config::size_lower, &Config::size_now, &Config::size_upper,
                       &Config::growth_step, &Config::shrink_threshold}) {
        Config invalid = cfg;
        invalid.*field = -2;
        refused(invalid);
        if (sizeof(std::intptr_t) < sizeof(std::int64_t)) {
            invalid.*field = (std::numeric_limits<std::int64_t>::max)();
            refused(invalid);
        }
    }
    for (int page : {-1, 128, 300, 131072}) {
        cfg.page_size = page;
        refused(cfg);
    }
    cfg.page_size = 0;
    cfg.max_dbs = 0;
    refused(cfg);
    cfg.max_dbs = MDBX_MAX_DBI + 1;
    refused(cfg);
    cfg.max_dbs = (std::int64_t{1} << 32) + 10;
    refused(cfg);
    cfg.max_dbs = MDBX_MAX_DBI;
    cfg.max_readers = -1;
    refused(cfg);
    cfg.max_readers = 32768;
    refused(cfg);
    cfg.max_readers = 32767;
    MDBXC_TEST_ASSERT(cfg.validate());
    cfg.max_readers = 0;
    cfg.max_dbs = 2;
    const auto unit = 1024 * 1024;
    cfg.size_lower = 16 * unit;
    cfg.size_upper = 8 * unit;
    refused(cfg); // now == -1 does not excuse inconsistent bounds
    cfg.size_upper = -1;
    cfg.size_now = 8 * unit;
    refused(cfg);
    cfg.size_lower = -1;
    cfg.size_upper = 4 * unit;
    refused(cfg);
    cfg.size_upper = -1;
    cfg.storage_mode = static_cast<StorageMode>(99);
    refused(cfg, MDBX_INCOMPATIBLE);
    cfg.storage_mode = StorageMode::InitializeEmpty;
    cfg.read_only = true;
    refused(cfg, MDBX_INCOMPATIBLE);
    MDBXC_TEST_ASSERT(!std::ifstream(cfg.pathname.c_str()).good());

    cfg.pathname = "size-only.mdbx";
    cfg.read_only = false;
    MDBXC_TEST_ASSERT(cfg.validate());
    auto connection = Connection::create(cfg);
    auto reader = connection->transaction(mdbxc::TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(connection->inspect_environment(reader).current >= 8 * unit);
}

void native_names(bool tracking) {
    Config cfg;
    cfg.track_table_bindings = tracking;
    cfg.pathname = std::string("wrong.mdbx") + '\0' + "other";
    refused(cfg);
    MDBXC_TEST_ASSERT(!std::ifstream("wrong.mdbx").good());
    cfg.pathname = tracking ? "tracked.mdbx" : "ordinary.mdbx";
    auto conn = Connection::create(cfg);
    using Map = mdbxc::KeyValueTable<std::string, std::string>;
    Map data(conn, "rows");
    const std::string binary("a\0b", 3);
    data.insert_or_assign(binary, binary);
    data.insert_or_assign("a", "prefix");
    for (const auto& name : {std::string(), std::string("rows") + '\0' + "more"}) {
        bool denied = false;
        try { Map invalid(conn, name); }
        catch (const std::invalid_argument&) { denied = true; }
        MDBXC_TEST_ASSERT(denied);
    }
    bool denied = false;
    try { conn->backup_to(std::string("wrong.mdbx") + '\0' + "extra"); }
    catch (const std::invalid_argument&) { denied = true; }
    MDBXC_TEST_ASSERT(denied && !std::ifstream("wrong.mdbx").good());
    MDBXC_TEST_ASSERT(data.at(binary) == binary && data.at("a") == "prefix");
}

} // namespace

int main() {
    geometry();
    native_names(false);
    native_names(true);
}
