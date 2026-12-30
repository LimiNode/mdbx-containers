#include <mdbx_containers/KeyValueTable.hpp>
#include "../test_assert.hpp"
#include <cstdint>
#include <limits>
#include <iostream>

namespace {
using Inv = mdbxc::V101Inventory;
using Conn = mdbxc::Connection;
using Mode = mdbxc::StorageMode;
using U = std::uint32_t;
using Wide = std::uint64_t;
using Map = mdbxc::KeyValueTable<U, U>;

template<class Fn>
void refused(Fn fn) {
    try { fn(); }
    catch (const mdbxc::MdbxException& error) {
        MDBXC_TEST_ASSERT(error.error_code() == MDBX_INCOMPATIBLE);
        return;
    }
    throw std::runtime_error("Expected a storage incompatibility");
}

void unchanged(mdbxc::Config cfg) {
    cfg.storage_mode = Mode::Unchecked;
    cfg.read_only = true;
    auto conn = Conn::create(cfg);
    auto txn = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(!mdbxc::detail::storage_v1::Catalog::present(txn.handle()));
    MDBXC_TEST_ASSERT(conn->named_table_count(txn) == 2);
    const auto rows = Map::open_existing(conn, "narrow", txn);
    MDBXC_TEST_ASSERT(rows.count(txn) == 2 && rows.at(0, txn) == 111 && rows.at(U(1) << 31, txn) == 222);
}

Inv expected() {
    Inv plan;
    plan.evidence = "v1.0.1 isolated writer / fixture 1";
    const std::uint32_t one = 1;
    const bool little = *reinterpret_cast<const unsigned char*>(&one) != 0;
    plan.abi = sizeof(long) == 8 ? (little ? Inv::Abi::LittleLP64 : Inv::Abi::BigLP64)
                                 : (little ? Inv::Abi::LittleLLP64 : Inv::Abi::BigLLP64);
    plan.tables.push_back({"narrow", Inv::Keys::U32, {{0, 111}, {U(1) << 31, 222}}});
    plan.tables.push_back({"wide", Inv::Keys::U64,
                           {{(Wide(1) << 32) + 7, 333}, {(std::numeric_limits<Wide>::max)(), 444}}});
    return plan;
}

void reject(mdbxc::Config cfg, Inv plan) {
    refused([&cfg, &plan] { Conn::adopt_v101_copy(cfg, plan); });
    unchanged(cfg);
}

mdbxc::detail::storage_v1::Lineage verify(mdbxc::Config cfg) {
    cfg.read_only = true;
    auto conn = Conn::create(cfg);
    refused([&conn] { mdbxc::KeyValueTable<std::int32_t, U> mismatch(conn, "narrow"); });
    Map rows(conn, "narrow");
    mdbxc::KeyValueTable<Wide, U> wide(conn, "wide");
    MDBXC_TEST_ASSERT(rows.at(0) == 111 && rows.at(U(1) << 31) == 222);
    MDBXC_TEST_ASSERT(wide.at((Wide(1) << 32) + 7) == 333 && wide.at((std::numeric_limits<Wide>::max)()) == 444);
    auto reader = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
    MDBX_dbi dbi;
    mdbxc::check_mdbx(mdbx_dbi_open(reader.handle(), "_mdbxc_formats", MDBX_DB_DEFAULTS, &dbi), "Read catalog");
    MDBX_val key = mdbxc::SerializeScratch::view("\0", 1), value;
    mdbxc::check_mdbx(mdbx_get(reader.handle(), dbi, &key, &value), "Read receipt");
    const auto receipt = mdbxc::detail::storage_v1::decode_header({
        static_cast<const unsigned char*>(value.iov_base), value.iov_len});
    MDBXC_TEST_ASSERT(receipt.last == 2);
    return receipt.lineage;
}
} // namespace

int main() {
    mdbxc::Config cfg;
    cfg.page_size = 4096;
    cfg.storage_mode = Mode::Checked;
    cfg.pathname = "signed.mdbx";
    cfg.read_only = true;
    refused([&cfg] { mdbxc::KeyValueTable<std::int32_t, U> old(cfg, "rows"); });
    refused([&cfg] { Map alias(cfg, "rows"); });
    refused([&cfg] { Conn::create(cfg); });
    cfg.read_only = false;
    cfg.pathname = "copy.mdbx";
    refused([&cfg] { Conn::create(cfg); });
    auto plan = expected();
    plan.evidence.clear();
    reject(cfg, plan);
    plan = expected();
    plan.abi = Inv::Abi::Unknown;
    reject(cfg, plan);
    plan = expected();
    plan.tables.pop_back();
    reject(cfg, plan);
    plan = expected();
    plan.tables.back().keys = Inv::Keys::U32;
    reject(cfg, plan);
    plan = expected();
    plan.tables.back().rows.pop_back();
    reject(cfg, plan);
    plan = expected();
    ++plan.tables.back().rows.back().second;
    reject(cfg, plan);
    plan = expected();
    cfg.read_only = true;
    reject(cfg, plan);
    cfg.read_only = false;

    Conn::adopt_v101_copy(cfg, plan);
    const auto lineage = verify(cfg);
    Conn::adopt_v101_copy(cfg, plan);
    MDBXC_TEST_ASSERT(verify(cfg) == lineage);
    plan.evidence += " other";
    refused([&cfg, &plan] { Conn::adopt_v101_copy(cfg, plan); });
    MDBXC_TEST_ASSERT(verify(cfg) == lineage);
    std::cout << "v1.0.1: checked refusal, atomic adoption, read-only reopen, equivalent retry, conflicting claim OK\n";
}
