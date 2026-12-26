#include "test_assert.hpp"
#include <mdbx_containers.hpp>

#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Wide = std::uint32_t;
using Narrow = std::uint8_t;
using Connection = std::shared_ptr<mdbxc::Connection>;

template<class Operation>
void expect_invalid_key(Operation read) {
    try {
        read();
    } catch (const std::runtime_error& error) {
        if (std::string(error.what()) != "deserialize_key: integer value out of range") throw;
        return;
    }
    MDBXC_TEST_ASSERT(false);
}

void seed(const Connection& conn) {
    // All these keys use INTEGERKEY with the same four-byte physical width.
    // 256 is a valid Wide key but would alias 0 after unchecked narrowing.
    mdbxc::KeyValueTable<Wide, unsigned> rows(conn, "rows");
    MDBXC_TEST_ASSERT(rows.insert(0, 11));
    MDBXC_TEST_ASSERT(rows.insert(256, 99));
    mdbxc::KeyTable<Wide> keys(conn, "keys");
    MDBXC_TEST_ASSERT(keys.insert(256));
    mdbxc::KeyMultiValueTable<Wide, unsigned> multi(conn, "multi");
    multi.insert(0, 11);
    multi.insert(256, 99);
    mdbxc::KeyOrderedMultiValueTable<Wide, unsigned> ordered(conn, "ordered");
    ordered.insert(256, 99);
    mdbxc::AnyValueTable<Wide> any(conn, "any");
    any.set(256, 99u);
}

void check_reads(const Connection& conn) {
    mdbxc::KeyValueTable<Narrow, unsigned> rows(conn, "rows", MDBX_DB_DEFAULTS);
    MDBXC_TEST_ASSERT(rows.at(0) == 11);
    expect_invalid_key([&rows]() { (void)rows.retrieve_all(); });
    expect_invalid_key([&rows]() { (void)rows.lower_bound(1); });

    mdbxc::KeyTable<Narrow> keys(conn, "keys", MDBX_DB_DEFAULTS);
    expect_invalid_key([&keys]() { (void)keys.lower_bound(1); });
    mdbxc::KeyMultiValueTable<Narrow, unsigned> multi(conn, "multi", MDBX_DB_DEFAULTS);
    expect_invalid_key([&multi]() { (void)multi.retrieve_all_vector(); });
    mdbxc::KeyOrderedMultiValueTable<Narrow, unsigned> ordered(conn, "ordered", MDBX_DB_DEFAULTS);
    expect_invalid_key([&ordered]() { (void)ordered.retrieve_all_vector(); });
    mdbxc::AnyValueTable<Narrow> any(conn, "any", MDBX_DB_DEFAULTS);
    expect_invalid_key([&any]() { (void)any.keys(); });
}

void check_rollback(const Connection& conn) {
    using Table = mdbxc::KeyMultiValueTable<Narrow, unsigned>;
    Table multi(conn, "multi", MDBX_DB_DEFAULTS);
    // Reconcile removes key 0 before it reaches 256. Its own transaction
    // must abort on the decode error, including the first deletion.
    expect_invalid_key([&multi]() { multi.reconcile(std::vector<Table::value_type>()); });
}

void verify(const Connection& conn) {
    mdbxc::KeyValueTable<Wide, unsigned> rows(conn, "rows", MDBX_DB_DEFAULTS);
    MDBXC_TEST_ASSERT(rows.at(0) == 11 && rows.at(256) == 99);
    mdbxc::KeyMultiValueTable<Wide, unsigned> multi(conn, "multi", MDBX_DB_DEFAULTS);
    const auto values = multi.retrieve_all_vector();
    MDBXC_TEST_ASSERT(values.size() == 2);
    MDBXC_TEST_ASSERT(values[0].first == 0 && values[0].second == 11);
    MDBXC_TEST_ASSERT(values[1].first == 256 && values[1].second == 99);
}

} // namespace

int main() {
    try {
        mdbxc::Config config;
        config.pathname = "numeric-decode.mdbx";
        seed(mdbxc::Connection::create(config));
        config.read_only = true;
        check_reads(mdbxc::Connection::create(config));
        config.read_only = false;
        check_rollback(mdbxc::Connection::create(config));
        config.read_only = true;
        verify(mdbxc::Connection::create(config));
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
