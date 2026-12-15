#include "test_assert.hpp"
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/TableSequence.hpp>
#include <mdbx_containers/TransactionTable.hpp>

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace mdbxc;
using Status = TableOpenStatus;
using Mode = TableOpenMode;
using Table = KeyValueTable<std::string, std::string>;

MappedBytes bytes(const std::string& value) {
    return MappedBytes{reinterpret_cast<const unsigned char*>(value.data()), value.size()};
}

std::string copy(MappedBytes value) {
    return value.size ? std::string(reinterpret_cast<const char*>(value.data), value.size) : std::string();
}

void publication(const std::shared_ptr<Connection>& conn) {
    Table side(conn, "sequence");
    TableSequence counter(side);
    TransactionTable rows, index, probe;
    auto txn = conn->transaction();
    MDBXC_TEST_ASSERT(rows.open(conn, "rows", Mode::Existing, txn) == Status::NotFound);
    MDBXC_TEST_ASSERT(rows.open(conn, "", Mode::CreateOnly, txn) == Status::InvalidName);
    MDBXC_TEST_ASSERT(rows.open(conn, std::string("a\0b", 3), Mode::CreateOnly, txn) == Status::InvalidName);
    MDBXC_TEST_ASSERT(rows.open(conn, "_mdbxc_reserved", Mode::CreateOnly, txn) == Status::InvalidName);
    MDBXC_TEST_ASSERT(rows.open(conn, "rows", Mode::CreateOnly, txn) == Status::Opened);
    MDBXC_TEST_ASSERT(index.open(conn, "index", Mode::CreateOnly, txn) == Status::Opened);
    MDBXC_TEST_ASSERT(probe.open(conn, "rows", Mode::CreateOnly, txn) == Status::AlreadyExists);
    MDBXC_TEST_ASSERT(probe.open(conn, "rows", Mode::Existing, txn) == Status::Opened);
    MDBXC_TEST_ASSERT(rows.insert(bytes("a"), bytes("old"), txn));
    MDBXC_TEST_ASSERT(!rows.insert(bytes("a"), bytes("lost"), txn));
    MDBXC_TEST_ASSERT(!rows.update(bytes("missing"), bytes("x"), txn));
    MDBXC_TEST_ASSERT(!rows.erase(bytes("missing"), txn));
    MDBXC_TEST_ASSERT(rows.update(bytes("a"), bytes("new"), txn));
    MDBXC_TEST_ASSERT(index.upsert(bytes("a"), bytes("i"), txn));
    MDBXC_TEST_ASSERT(rows.count(txn) == 1 && index.count(txn) == 1 && probe.count(txn) == 1);
    txn.rollback();
    txn.begin();
    MDBXC_TEST_ASSERT(rows.open(conn, "rows", Mode::Existing, txn) == Status::NotFound);
    MDBXC_TEST_ASSERT(index.open(conn, "index", Mode::Existing, txn) == Status::NotFound);
    MDBXC_TEST_ASSERT(rows.open(conn, "rows", Mode::CreateOnly, txn) == Status::Opened);
    auto moved = std::move(txn);
    MDBXC_TEST_ASSERT(rows.count(moved) == 0);
    for (unsigned i = 0; i != 1024; ++i) {
        MDBXC_TEST_ASSERT(rows.insert(bytes("a:" + std::to_string(i)), bytes("filler"), moved));
    }
    const std::string binary("\0\xff", 2);
    MDBXC_TEST_ASSERT(rows.insert(bytes("p:1"), bytes(binary), moved));
    MDBXC_TEST_ASSERT(rows.upsert(bytes("p:2"), MappedBytes{}, moved));
    MDBXC_TEST_ASSERT(rows.insert(bytes("p:3"), bytes("gone"), moved));
    MDBXC_TEST_ASSERT(rows.erase(bytes("p:3"), moved));
    MDBXC_TEST_ASSERT(rows.upsert(bytes("z"), bytes("z"), moved));
    MDBXC_TEST_ASSERT(rows.insert(bytes("\xff\xff"), bytes("last"), moved));
    MDBXC_TEST_ASSERT(rows.insert(bytes("\xff\xff\xff"), bytes("last+1"), moved));
    moved.commit();
    ReadBudget budget(ReadLimits{});
    const auto visit = [](MappedBytes) { return true; };
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes("z"), budget, visit, moved) == ReadStatus::InvalidTransaction);
    moved.begin();
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes("z"), budget, visit, moved) == ReadStatus::InvalidTransaction);
    MDBXC_TEST_ASSERT(rows.open(conn, "rows", Mode::Existing, moved) == Status::Opened);
    const auto activation = moved.activation_id();
    const auto inspect = [&rows, &moved, &budget, &visit, &binary, &conn, &counter](MappedBytes value) {
        int refused = 0;
        try { rows.erase(bytes("p:1"), moved); } catch (const std::logic_error&) { ++refused; }
        try { moved.commit(); } catch (const std::logic_error&) { ++refused; }
        try { moved.rollback(); } catch (const std::logic_error&) { ++refused; }
        try { moved.mark_uncommittable(); } catch (const std::logic_error&) { ++refused; }
        try { counter.next(moved); } catch (const std::logic_error&) { ++refused; }
        MDBXC_TEST_ASSERT(rows.with_value_view(bytes("z"), budget, visit, moved) == ReadStatus::InvalidTransaction);
        MDBXC_TEST_ASSERT(rows.open(conn, "rows", Mode::Existing, moved) == Status::InvalidTransaction);
        MDBXC_TEST_ASSERT(rows.with_value_view(bytes("z"), budget, visit, moved) == ReadStatus::InvalidTransaction);
        MDBXC_TEST_ASSERT(refused == 5 && copy(value) == binary);
        return false;
    };
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes("p:1"), budget, inspect, moved) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(moved.is_active(activation) && budget.usage().probes == 1);
    moved.rollback();
}

void seek(const std::shared_ptr<Connection>& conn) {
    TransactionTable rows;
    auto txn = conn->transaction(TransactionMode::READ_ONLY);
    bool refused = false;
    try { txn.mark_uncommittable(); } catch (const std::logic_error&) { refused = true; }
    MDBXC_TEST_ASSERT(refused && txn.is_active_on_this_thread());
    MDBXC_TEST_ASSERT(rows.open(conn, "absent", Mode::CreateOnly, txn) == Status::InvalidTransaction);
    MDBXC_TEST_ASSERT(rows.open(conn, "rows", Mode::Existing, txn) == Status::Opened);
    ReadLimits limits;
    limits.max_probes = 3;
    limits.max_bytes = 8;
    limits.max_records = 2;
    limits.max_key_bytes = 3;
    limits.max_value_bytes = 2;
    for (const bool reverse : {false, true}) {
        ReadBudget budget(limits);
        std::string keys;
        const auto append = [&keys](MappedBytes key, MappedBytes) { keys += copy(key); return true; };
        MDBXC_TEST_ASSERT(rows.for_each_prefix_view(bytes("p:"), budget, append, txn, reverse) == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(keys == (reverse ? "p:2p:1" : "p:1p:2"));
        MDBXC_TEST_ASSERT(budget.usage().bytes == 8 && budget.usage().probes == 3);
        MDBXC_TEST_ASSERT(rows.for_each_prefix_view(bytes("p:"), budget, append, txn) == ReadStatus::LimitExceeded);
    }
    ReadBudget budget(ReadLimits{});
    std::string keys;
    const auto stop = [&keys](MappedBytes key, MappedBytes) { keys = copy(key); return false; };
    MDBXC_TEST_ASSERT(rows.for_each_from_view(bytes("p:2"), budget, stop, txn, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "p:2");
    MDBXC_TEST_ASSERT(rows.for_each_from_view(bytes("p:2"), budget, stop, txn, true, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "p:1");
    MDBXC_TEST_ASSERT(rows.for_each_from_view(bytes("p:1"), budget, stop, txn, false, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "p:2");
    MDBXC_TEST_ASSERT(rows.for_each_from_view(bytes("p:3"), budget, stop, txn, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "p:2");
    MDBXC_TEST_ASSERT(rows.for_each_from_view(bytes("p:3"), budget, stop, txn) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "z");
    MDBXC_TEST_ASSERT(rows.for_each_prefix_view(bytes("\xff\xff"), budget, stop, txn, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "\xff\xff\xff");
    MDBXC_TEST_ASSERT(rows.for_each_prefix_view(bytes("never"), budget, stop, txn) == ReadStatus::Complete);
    unsigned calls = 0;
    const auto visit = [&calls](MappedBytes) { ++calls; return true; };
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes("absent"), budget, visit, txn) == ReadStatus::NotFound);
    limits.max_bytes = 4;
    ReadBudget too_small(limits);
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes("p:1"), too_small, visit, txn) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(too_small.exhausted() && calls == 0 && too_small.usage().bytes == 0);
    limits.max_bytes = 5;
    ReadBudget exact(limits);
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes("p:1"), exact, visit, txn) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes("p:2"), exact, visit, txn) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(exact.usage().bytes == 5 && calls == 1);
    txn.commit();
    txn.begin();
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes("z"), budget, visit, txn) == ReadStatus::InvalidTransaction);
}

int reverse_order(const MDBX_val* left, const MDBX_val* right) noexcept {
    return mdbx_get_keycmp(MDBX_DB_DEFAULTS)(right, left);
}

void custom_after_failed_create(const std::shared_ptr<Connection>& conn, const std::string& name, int method) {
    TransactionTable rows;
    {
        auto write = conn->transaction();
        MDBXC_TEST_ASSERT(rows.open(conn, name, Mode::CreateOnly, write) == Status::Opened);
        if (method == 0) write.rollback();
        if (method == 1) {
            write.mark_uncommittable();
            MDBXC_TEST_ASSERT(!write.is_active_on_this_thread() && write.handle());
            bool failed = false;
            try { write.commit(); } catch (const MdbxException&) { failed = true; }
            MDBXC_TEST_ASSERT(failed && !write.is_active_on_this_thread());
        }
        // method 2 discards the guard.
    }
    auto write = conn->transaction();
    MDBXC_TEST_ASSERT(rows.open(conn, name, Mode::Existing, write) == Status::NotFound);
    MDBX_dbi dbi;
#   ifdef _MSC_VER
#       pragma warning(push)
#       pragma warning(disable: 4996)
#   elif defined(__GNUC__)
#       pragma GCC diagnostic push
#       pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#   endif
    check_mdbx(mdbx_dbi_open_ex(write.handle(), name.c_str(), MDBX_CREATE, &dbi, reverse_order, nullptr),
               "Open native custom-order table");
#   ifdef _MSC_VER
#       pragma warning(pop)
#   elif defined(__GNUC__)
#       pragma GCC diagnostic pop
#   endif
    // A native custom handle created earlier in this activation is fresh too.
    // Do not mistake its flags (or FRESH alone) for built-in order.
    MDBXC_TEST_ASSERT(rows.open(conn, name, Mode::Existing, write) == Status::UnverifiedComparator);
    write.commit();
    Table ordinary(conn, name, MDBX_DB_DEFAULTS);
    ordinary.insert("a", "1");
    ordinary.insert("b", "2");
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(conn->inspect_table(name, read).status == TableStatus::FlagsMatch);
    MDBXC_TEST_ASSERT(rows.open(conn, name, Mode::Existing, read) == Status::UnverifiedComparator);
    MDBXC_TEST_ASSERT(ordinary.at("a", read) == "1");
    char a = 'a', b = 'b';
    MDBX_val ka{&a, 1}, kb{&b, 1};
    MDBXC_TEST_ASSERT(mdbx_cmp(read.handle(), dbi, &ka, &kb) > 0);
}

void aliases(const std::shared_ptr<Connection>& conn) {
    conn->begin();
    auto stale = conn->current_txn();
    const auto old_id = stale->activation_id();
    TransactionTable rows;
    MDBXC_TEST_ASSERT(rows.open(conn, "rows", Mode::Existing, *stale) == Status::Opened);
    stale->commit();
    MDBXC_TEST_ASSERT(!conn->current_txn());
    conn->begin();
    const auto current = conn->current_txn();
    MDBXC_TEST_ASSERT(current && current != stale && !current->is_active(old_id));
    bool refused = false;
    try { stale->begin(); } catch (const std::exception&) { refused = true; }
    MDBXC_TEST_ASSERT(refused && conn->current_txn() == current);
    ReadBudget budget(ReadLimits{});
    const auto visit = [](MappedBytes) { return true; };
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes("z"), budget, visit, *current) == ReadStatus::InvalidTransaction);
    stale.reset();
    MDBXC_TEST_ASSERT(conn->current_txn() == current && current->is_active_on_this_thread());
    conn->rollback();
    MDBXC_TEST_ASSERT(!conn->current_txn());
}

void provenance(const std::shared_ptr<Connection>& conn) {
    Table wrapper(conn, "typed");
    KeyValueTable<std::uint64_t, std::string> ints(conn, "numbers");
    KeyValueTable<std::uint32_t, std::string> narrow(conn, "narrow");
    wrapper.insert("key", "value");
    ints.insert(42, "forty-two");
    narrow.insert(42, "small");
    TransactionTable rows;
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    const auto count = conn->named_table_count(read);
    const auto info = conn->inspect_table("numbers", read, TableKeyOrder::UInt64);
    MDBXC_TEST_ASSERT(info.status == TableStatus::FlagsMatch && info.entries == 1);
    MDBXC_TEST_ASSERT(conn->inspect_table("numbers", read, TableKeyOrder::Bytewise).status == TableStatus::Incompatible);
    MDBXC_TEST_ASSERT(conn->inspect_table("typed", read, TableKeyOrder::Bytewise).status == TableStatus::FlagsMatch);
    MDBXC_TEST_ASSERT(conn->inspect_table("absent", read, TableKeyOrder::UInt64).status == TableStatus::Missing);
    // Narrow integer tables match the catalog flags but not a strict 64-bit binding.
    MDBXC_TEST_ASSERT(conn->inspect_table("narrow", read, TableKeyOrder::UInt64).status == TableStatus::FlagsMatch);
    MDBXC_TEST_ASSERT(conn->named_table_count(read) == count);
    MDBXC_TEST_ASSERT(rows.open(conn, "typed", Mode::Existing, read) == Status::Opened);
    MDBXC_TEST_ASSERT(rows.open(conn, "numbers", Mode::Existing, read) == Status::FlagsMismatch);
    MDBXC_TEST_ASSERT(rows.open(conn, "narrow", Mode::Existing, read, TableKeyOrder::UInt64) == Status::FlagsMismatch);
    MDBXC_TEST_ASSERT(rows.open(conn, "numbers", Mode::Existing, read, TableKeyOrder::UInt64) == Status::Opened);
    ReadBudget budget(ReadLimits{});
    const auto visit = [](MappedBytes v) { return copy(v) != "forty-two"; };
    MDBXC_TEST_ASSERT(rows.with_value_view(42, budget, visit, read) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(budget.usage().bytes == sizeof(std::uint64_t) + 9);
    MDBXC_TEST_ASSERT(rows.with_value_view(43, budget, visit, read) == ReadStatus::NotFound);
    MDBXC_TEST_ASSERT(rows.for_each_prefix_view(MappedBytes{}, budget,
        [](MappedBytes, MappedBytes) { return false; }, read) == ReadStatus::IncompatibleTable);
}

void simultaneous_open(const Config& config) {
    auto conn = Connection::create(config);
    std::atomic<int> ready(0);
    std::exception_ptr errors[2];
    const auto action = [&conn, &ready, &errors](unsigned i) {
        try {
            auto txn = conn->transaction(TransactionMode::READ_ONLY);
            ++ready;
            while (ready.load() < 2) std::this_thread::yield();
            TransactionTable rows;
            MDBXC_TEST_ASSERT(rows.open(conn, "typed", Mode::Existing, txn) == Status::Opened);
            MDBXC_TEST_ASSERT(rows.count(txn) == 1);
        } catch (...) {
            errors[i] = std::current_exception();
            ready.store(2);
        }
    };
    std::thread a(action, 0), b(action, 1);
    a.join();
    b.join();
    for (const auto& error : errors) if (error) std::rethrow_exception(error);
}

} // namespace

int main() {
    using mdbxc::MdbxException;
    using mdbxc::StorageFailure;
    for (int code : {MDBX_MAP_FULL, MDBX_TXN_FULL, MDBX_DBS_FULL})
        MDBXC_TEST_ASSERT(MdbxException("capacity", code).failure() == StorageFailure::Capacity);
    for (int code : {MDBX_CORRUPTED, MDBX_PAGE_NOTFOUND, MDBX_INVALID})
        MDBXC_TEST_ASSERT(MdbxException("corrupt", code).failure() == StorageFailure::Corrupt);
    for (int code : {MDBX_INCOMPATIBLE, MDBX_VERSION_MISMATCH})
        MDBXC_TEST_ASSERT(MdbxException("schema", code).failure() == StorageFailure::Incompatible);
    MDBXC_TEST_ASSERT(MdbxException("other").failure() == StorageFailure::Other);
    mdbxc::Config config;
    config.pathname = "data/transaction-table.mdbx";
    config.max_dbs = 16;
    config.track_table_bindings = true;
    {
        const auto conn = mdbxc::Connection::create(config);
        publication(conn);
        seek(conn);
        aliases(conn);
        provenance(conn);
        custom_after_failed_create(conn, "rolled-back", 0);
        custom_after_failed_create(conn, "failed", 1);
        custom_after_failed_create(conn, "discarded", 2);
    }
    config.read_only = true;
    seek(mdbxc::Connection::create(config));
    simultaneous_open(config);
    config.track_table_bindings = false;
    auto conn = mdbxc::Connection::create(config);
    Table ordinary(conn, "typed");
    auto read = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
    TransactionTable rows;
    MDBXC_TEST_ASSERT(rows.open(conn, "typed", Mode::Existing, read) == Status::UnverifiedComparator);
    MDBXC_TEST_ASSERT(ordinary.at("key", read) == "value");
}
