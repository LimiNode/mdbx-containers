#include <mdbx_containers.hpp>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace {

void check_size(mdbxc::Connection& connection, std::uint32_t expected) {
    MDBX_envinfo info = {};
    if (mdbx_env_info_ex(connection.env_handle(), nullptr, &info, sizeof(info)) != MDBX_SUCCESS ||
        info.mi_dxb_pagesize != expected) {
        throw std::runtime_error("unexpected database page size");
    }
}

void check_creation(std::int64_t requested, std::uint32_t expected) {
    mdbxc::Config config;
    config.pathname = "pages_" + std::to_string(requested) + ".mdbx";
    config.page_size = requested;
    const std::string normal = config.pathname + ".normal";
    const std::string compact = config.pathname + ".compact";
    {
        auto connection = mdbxc::Connection::create(config);
        check_size(*connection, expected);
        mdbxc::KeyValueTable<int, int> rows(connection, "rows");
        rows.insert_or_assign(42, 17);
        mdbxc::BackupOptions options;
        options.mode = mdbxc::BackupMode::Normal;
        connection->backup_to(normal, options);
        options.mode = mdbxc::BackupMode::Compact;
        connection->backup_to(compact, options);
    }
    config.page_size = expected == 4096 ? 0 : 4096;
    for (const auto& path : {config.pathname, normal, compact}) {
        mdbxc::Config reopen = config;
        reopen.pathname = path;
        reopen.read_only = path != config.pathname;
        auto connection = mdbxc::Connection::create(reopen);
        check_size(*connection, expected);
        mdbxc::KeyValueTable<int, int> rows(connection, "rows");
        const auto data = rows.retrieve_all();
        if (data.size() != 1 || data.at(42) != 17) {
            throw std::runtime_error("page size fixture did not survive reopen");
        }
    }
}

} // namespace

int main() {
    mdbxc::Config config;
    config.pathname = "unused.mdbx";
    if (config.page_size != 0 || !config.validate()) {
        throw std::runtime_error("unexpected wrapper default");
    }
    config.page_size = -1;
    if (config.validate()) {
        throw std::runtime_error("native negative sentinel unexpectedly accepted");
    }
    check_creation(0, MDBX_MIN_PAGESIZE);
    check_creation(256, 256);
    check_creation(4096, 4096);
    return 0;
}
