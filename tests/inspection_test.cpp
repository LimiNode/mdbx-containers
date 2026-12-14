#include "test_assert.hpp"
#include <mdbx_containers/KeyValueTable.hpp>
#include <cstdint>
#include <stdexcept>
#include <string>

namespace {

using mdbxc::TableStatus;
using mdbxc::TransactionMode;
using Table = mdbxc::KeyValueTable<std::string, std::string>;

template<class Action>
void expect_invalid(Action action) {
    bool caught = false;
    try { action(); } catch (const std::invalid_argument&) { caught = true; }
    MDBXC_TEST_ASSERT(caught);
}

int custom(const MDBX_val* left, const MDBX_val* right) noexcept {
    return mdbx_get_keycmp(MDBX_DB_DEFAULTS)(left, right);
}

void check_snapshot(mdbxc::Connection& conn, const mdbxc::Transaction& txn, bool read_only) {
    const auto id = txn.activation_id();
    const auto info = conn.inspect_environment(txn);
    auto* env = conn.env_handle();
    MDBX_envinfo actual{};
    mdbxc::check_mdbx(mdbx_env_info_ex(env, txn.handle(), &actual, sizeof(actual)), "Native geometry");
    MDBXC_TEST_ASSERT(info.current == actual.mi_geo.current && info.growth == actual.mi_geo.grow);
    MDBXC_TEST_ASSERT(info.lower <= info.current && info.upper >= info.current);
    MDBXC_TEST_ASSERT(info.page_size == actual.mi_dxb_pagesize && info.max_dbs == 12);
    MDBXC_TEST_ASSERT(info.read_only == read_only && !info.write_map);
    MDBXC_TEST_ASSERT(info.max_key_bytes == static_cast<std::size_t>(
        mdbx_env_get_maxkeysize_ex(env, MDBX_DB_DEFAULTS)));
    MDBXC_TEST_ASSERT(info.max_dupsort_value_bytes == static_cast<std::size_t>(
        mdbx_env_get_maxvalsize_ex(env, MDBX_DUPSORT)));
    MDBXC_TEST_ASSERT(conn.max_dupsort_value_size() == 32 && info.max_dupsort_value_bytes > 32);
    MDBXC_TEST_ASSERT(info.max_value_bytes > info.max_key_bytes);
    MDBXC_TEST_ASSERT(conn.named_table_count(txn) == 3 && info.catalog_entries == 4);
    const auto found = conn.inspect_table("present", txn);
    MDBXC_TEST_ASSERT(found.status == TableStatus::Compatible && found.entries == 1);
    MDBXC_TEST_ASSERT(found.depth != 0 && found.leaf_pages == 1 && found.overflow_pages > 0);
    MDBXC_TEST_ASSERT(conn.inspect_table("missing", txn).status == TableStatus::Missing);
    MDBXC_TEST_ASSERT(conn.inspect_table("empty", txn).status == TableStatus::Incompatible);
    const auto empty = conn.inspect_table("empty", txn, MDBX_DUPSORT);
    MDBXC_TEST_ASSERT(empty.status == TableStatus::Compatible && empty.entries == 0);
    MDBXC_TEST_ASSERT(empty.flags == MDBX_DUPSORT && conn.named_table_count(txn) == 3);
    expect_invalid([&conn, &txn]() { conn.inspect_table("empty", txn, MDBX_CREATE); });
    expect_invalid([&conn, &txn]() { conn.inspect_table("empty", txn, MDBX_DB_ACCEDE); });
    expect_invalid([&conn, &txn]() { conn.inspect_table("_mdbxc_reserved", txn); });
    expect_invalid([&conn, &txn]() { conn.inspect_table(std::string("present\0x", 9), txn); });
    MDBXC_TEST_ASSERT(txn.is_active(id));
}

} // namespace

int main() {
    mdbxc::Config config;
    config.pathname = "data/inspect.mdbx";
    config.max_dbs = 12;
    config.max_dupsort_value_size = 32;
    {
        const auto conn = mdbxc::Connection::create(config);
        Table existing(conn, "present");
        existing.insert("key", std::string(131072, 'x'));
        Table empty(conn, "empty", MDBX_CREATE | MDBX_DUPSORT);
        auto write = conn->transaction();
        MDBX_dbi dbi = 0;
        // Independent native control: same comparison results, different function identity.
#       ifdef _MSC_VER
#           pragma warning(push)
#           pragma warning(disable: 4996)
#       elif defined(__GNUC__)
#           pragma GCC diagnostic push
#           pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#       endif
        mdbxc::check_mdbx(mdbx_dbi_open_ex(write.handle(), "other", MDBX_CREATE, &dbi, custom, nullptr),
                          "Create custom comparator table");
#       ifdef _MSC_VER
#           pragma warning(pop)
#       elif defined(__GNUC__)
#           pragma GCC diagnostic pop
#       endif
        mdbxc::check_mdbx(mdbx_dbi_open(write.handle(), nullptr, MDBX_DB_DEFAULTS, &dbi), "Open catalog");
        char bytes[] = "host";
        MDBX_val host{bytes, 4};
        mdbxc::check_mdbx(mdbx_put(write.handle(), dbi, &host, &host, MDBX_NOOVERWRITE), "Host row");
        write.commit();
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        check_snapshot(*conn, read, false);
        MDBXC_TEST_ASSERT(conn->inspect_table("other", read).status == TableStatus::Incompatible);
        auto foreign_config = config;
        foreign_config.pathname = "data/foreign-inspection.mdbx";
        auto foreign = mdbxc::Connection::create(foreign_config);
        expect_invalid([&foreign, &read]() { foreign->inspect_environment(read); });
        expect_invalid([&foreign, &read]() { foreign->inspect_table("empty", read); });
        expect_invalid([&foreign, &read]() { foreign->named_table_count(read); });
        read.commit();
        expect_invalid([&conn, &read]() { conn->inspect_environment(read); });
        expect_invalid([&conn, &read]() { conn->inspect_table("present", read); });
        write.begin();
        check_snapshot(*conn, write, false);
        write.rollback();
    }
    config.read_only = true;
    auto reopened = mdbxc::Connection::create(config);
    auto read = reopened->transaction(TransactionMode::READ_ONLY);
    check_snapshot(*reopened, read, true);
}
