// Independent current-format assertions and deliberately damaged test candidates.
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/AnyValueTable.hpp>
#include "../test_assert.hpp"
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

using I32 = std::int32_t;
using U32 = std::uint32_t;
using Rows = mdbxc::KeyValueTable<I32, U32>;
using Index = mdbxc::KeyValueTable<std::uint64_t, I32>;
using Metadata = mdbxc::KeyValueTable<std::string, std::string>;

int main(int argc, char** argv) {
    MDBXC_TEST_ASSERT(argc == 3);
    const std::string action = argv[1];
    mdbxc::Config cfg;
    cfg.pathname = argv[2];
    cfg.page_size = 4096;
    cfg.growth_step = 1024 * 1024;
    if (action == "tagged") {
        mdbxc::AnyValueTable<I32> any(cfg, "rows");
        any.set_type_tag_check(true);
        any.set<U32>(1, 123);
        MDBXC_TEST_ASSERT(any.get<U32>(1) == 123);
        return 0;
    }
    cfg.storage_mode = mdbxc::StorageMode::Checked;
    cfg.read_only = action == "i32" || action == "empty" || action == "zero";
    auto conn = mdbxc::Connection::create(cfg);
    auto reader = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
    if (action == "zero" || action == "negative-index-zero") {
        using Doubles = mdbxc::KeyValueTable<double, U32>;
        using DoubleIndex = mdbxc::KeyValueTable<std::uint64_t, double>;
        const auto rows = Doubles::open_existing(conn, "rows", reader);
        auto index = DoubleIndex::open_existing(conn, "by_value", reader);
        const auto zero_key = (std::uint64_t(7) << 32) | 1;
        const auto indexed = index.at(zero_key, reader);
        MDBXC_TEST_ASSERT(indexed == 0 && !std::signbit(indexed));
        MDBXC_TEST_ASSERT(rows.at(-0.0, reader) == 7 && rows.at(+0.0, reader) == 7);
        MDBXC_TEST_ASSERT(rows.at(-123.25, reader) == 99 && rows.at(0.125, reader) == 23);
        reader.commit();
        if (action == "negative-index-zero") index.insert_or_assign(zero_key, -0.0);
        return 0;
    }
    auto rows = Rows::open_existing(conn, "rows", reader);
    auto index = Index::open_existing(conn, "by_value", reader);
    auto metadata = Metadata::open_existing(conn, "metadata", reader);
    if (action == "empty") {
        MDBXC_TEST_ASSERT(!rows.count(reader) && !index.count(reader) && !metadata.count(reader));
        return 0;
    }
    if (action == "i32") {
        const std::vector<std::pair<I32, U32>> expected = {
            {INT32_MIN, 222}, {-1, 111}, {0, 111}, {1, UINT32_MAX}, {INT32_MAX, 333}};
        MDBXC_TEST_ASSERT(rows.at(0, reader) == 111 && rows.at(INT32_MIN, reader) == 222);
        MDBXC_TEST_ASSERT(rows.range<std::vector>(INT32_MIN, INT32_MAX, reader) == expected);
        MDBXC_TEST_ASSERT(rows.count_range(-1, 1, reader) == 3);
        MDBXC_TEST_ASSERT(index.count(reader) == 5 && index.at(std::uint64_t(111) << 32, reader) == 0);
        MDBXC_TEST_ASSERT(metadata.at("schema", reader) == "rows-by-value/1");
        std::cout << "Checked: 0 -> 111; INT32_MIN -> 222; -1..1: 3; ordered range and index match\n";
        return 0;
    }
    reader.commit();
    if (action == "value") rows.insert_or_assign(0, 222);
    else if (action == "index") index.insert_or_assign(std::uint64_t(111) << 32, INT32_MIN);
    else if (action == "metadata") metadata.insert_or_assign("schema", "unexpected");
    else throw std::runtime_error("unknown probe");
}
