#include "test_assert.hpp"
#include <mdbx_containers/KeyOrderedMultiValueTable.hpp>
#include <mdbx_containers/KeyTable.hpp>
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/TableSequence.hpp>
using ByteKV = mdbxc::KeyValueTable<std::string, std::string>;
using UIntKV = mdbxc::KeyValueTable<std::uint64_t, std::string>;

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Publication {
    std::promise<void> native_commit;
    std::promise<void> reader_waiting;
    bool observed_wait = false;
};
thread_local Publication* checkpoint = nullptr;
thread_local bool report_close_error = false;
const auto timeout = std::chrono::seconds(10);

} // namespace

namespace mdbxc {
namespace detail {

void before_binding_publication_for_test() noexcept {
    if (!checkpoint) return;
    auto waiting = checkpoint->reader_waiting.get_future();
    checkpoint->native_commit.set_value();
    checkpoint->observed_wait = waiting.wait_for(timeout) == std::future_status::ready;
}

void before_binding_wait_for_test() noexcept {
    // Called with the binding lock held. Never block or reenter the connection.
    if (!checkpoint) return;
    checkpoint->reader_waiting.set_value();
    checkpoint = nullptr; // A spurious wakeup must not signal twice.
}

int after_environment_close_for_test() noexcept {
    // The real handle has been released, as on a final flush failure.
    return report_close_error ? MDBX_EIO : MDBX_SUCCESS;
}

} // namespace detail
} // namespace mdbxc

namespace {

using namespace mdbxc;
using Table = KeyValueTable<std::string, std::string>;

MappedBytes bytes(const std::string& value) {
    return MappedBytes{reinterpret_cast<const unsigned char*>(value.data()), value.size()};
}

std::string copy(MappedBytes value) {
    return value.size ? std::string(reinterpret_cast<const char*>(value.data), value.size) : std::string();
}

template<class Fn>
void invalid(Fn run) {
    bool refused = false;
    try { run(); } catch (const std::invalid_argument&) { refused = true; }
    MDBXC_TEST_ASSERT(refused);
}

template<class Fn>
void expect_code(int code, Fn run) {
    bool refused = false;
    try { run(); } catch (const MdbxException& error) { refused = error.error_code() == code; }
    MDBXC_TEST_ASSERT(refused);
}

void publication(const std::shared_ptr<Connection>& conn) {
    Table side(conn, "sequence");
    TableSequence counter(side);
    for (const auto& name : {std::string(), std::string("a\0b", 3), std::string("_mdbxc_reserved")}) {
        auto write = conn->transaction();
        invalid([&conn, &name, &write] { ByteKV::create_only(conn, name, write); });
        MDBXC_TEST_ASSERT(!write.is_active_on_this_thread());
        write.rollback();
    }
    const std::string names[] = {"rows", "index", "meta"};
    for (unsigned n = 0; n <= 4; ++n) {
        auto write = conn->transaction();
        for (unsigned i = 0; i != n && i != 3; ++i) {
            if (n == 4 && i == 2) ByteKV::create_only(conn, names[i], write, {{"profile", "v1"}});
            else ByteKV::create_only(conn, names[i], write);
        }
        invalid([&conn, &names, &write] { ByteKV::open_existing(conn, names[0], write); });
        write.rollback();
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        for (const auto& name : names)
            expect_code(MDBX_NOTFOUND, [&conn, &name, &read] { ByteKV::open_existing(conn, name, read); });
    }
    {
        auto failed = conn->transaction();
        ByteKV::create_only(conn, "rows", failed);
        expect_code(MDBX_KEYEXIST, [&conn, &failed] {
            ByteKV::create_only(conn, "index", failed, {{"a", "1"}, {"a", "2"}});
        });
        MDBXC_TEST_ASSERT(!failed.is_active_on_this_thread());
        bool refused = false;
        try { failed.commit(); } catch (const MdbxException&) { refused = true; }
        MDBXC_TEST_ASSERT(refused);
    }
    auto txn = conn->transaction();
    ByteKV::create_only(conn, "rows", txn);
    ByteKV::create_only(conn, "index", txn, {{"a", "old"}});
    ByteKV::create_only(conn, "meta", txn, {{"profile", "v1"}});
    auto moved = std::move(txn);
    moved.commit();
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    auto rows = ByteKV::open_existing(conn, "rows", read);
    auto index = ByteKV::open_existing(conn, "index", read);
    MDBXC_TEST_ASSERT(ByteKV::open_existing(conn, "meta", read).at("profile", read) == "v1");
    MDBXC_TEST_ASSERT(index.at("a", read) == "old" && rows.count(read) == 0);
    read.commit();
    invalid([&conn, &read] { ByteKV::open_existing(conn, "rows", read); });
    moved.begin();
    expect_code(MDBX_KEYEXIST, [&conn, &moved] { ByteKV::create_only(conn, "rows", moved); });
    moved.rollback();
    moved.begin();
    MDBXC_TEST_ASSERT(!index.insert_bytes(bytes("a"), bytes("lost"), moved));
    MDBXC_TEST_ASSERT(!index.erase("missing", moved));
    MDBXC_TEST_ASSERT(index.store_bytes(bytes("a"), bytes("new"), moved));
    MDBXC_TEST_ASSERT(index.at("a", moved) == "new");
    for (unsigned i = 0; i != 1024; ++i) {
        MDBXC_TEST_ASSERT(rows.insert_bytes(bytes("a:" + std::to_string(i)), bytes("filler"), moved));
    }
    const std::string binary("\0\xff", 2);
    MDBXC_TEST_ASSERT(rows.insert_bytes(bytes("p:1"), bytes(binary), moved));
    MDBXC_TEST_ASSERT(rows.store_bytes(bytes("p:2"), MappedBytes{}, moved));
    MDBXC_TEST_ASSERT(rows.insert_bytes(bytes("p:3"), bytes("gone"), moved));
    MDBXC_TEST_ASSERT(rows.erase("p:3", moved));
    MDBXC_TEST_ASSERT(rows.store_bytes(bytes("z"), bytes("z"), moved));
    MDBXC_TEST_ASSERT(rows.insert_bytes(bytes("\xff\xff"), bytes("last"), moved));
    MDBXC_TEST_ASSERT(rows.insert_bytes(bytes("\xff\xff\xff"), bytes("last+1"), moved));
    moved.commit();
    ReadBudget budget(ReadLimits{});
    const auto visit = [](MappedBytes) { return true; };
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("z"), budget, visit, moved) == ReadStatus::InvalidTransaction);
    moved.begin();
    ReadBudget fresh(ReadLimits{});
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("z"), fresh, visit, moved) == ReadStatus::Complete);
    const auto activation = moved.activation_id();
    const auto inspect = [&rows, &moved, &budget, &visit, &binary, &conn, &counter](MappedBytes value) {
        int refused = 0;
        try { rows.erase("p:1", moved); } catch (const std::logic_error&) { ++refused; }
        try { moved.commit(); } catch (const std::logic_error&) { ++refused; }
        try { moved.rollback(); } catch (const std::logic_error&) { ++refused; }
        try { moved.mark_uncommittable(); } catch (const std::logic_error&) { ++refused; }
        try { counter.next(moved); } catch (const std::logic_error&) { ++refused; }
        MDBXC_TEST_ASSERT(rows.with_bytes(bytes("z"), budget, visit, moved) == ReadStatus::InvalidTransaction);
        invalid([&conn, &moved] { ByteKV::open_existing(conn, "rows", moved); });
        MDBXC_TEST_ASSERT(rows.with_bytes(bytes("z"), budget, visit, moved) == ReadStatus::InvalidTransaction);
        MDBXC_TEST_ASSERT(refused == 5 && copy(value) == binary);
        return false;
    };
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("p:1"), budget, inspect, moved) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(moved.is_active(activation) && budget.usage().probes == 1);
    moved.rollback();
}

void seek(const std::shared_ptr<Connection>& conn) {
    auto txn = conn->transaction(TransactionMode::READ_ONLY);
    bool refused = false;
    try { txn.mark_uncommittable(); } catch (const std::logic_error&) { refused = true; }
    MDBXC_TEST_ASSERT(refused && txn.is_active_on_this_thread());
    invalid([&conn, &txn] { ByteKV::create_only(conn, "absent", txn); });
    auto rows = ByteKV::open_existing(conn, "rows", txn);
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
        MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), budget, append, txn, reverse) == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(keys == (reverse ? "p:2p:1" : "p:1p:2"));
        MDBXC_TEST_ASSERT(budget.usage().bytes == 8 && budget.usage().probes == 3);
        MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), budget, append, txn) == ReadStatus::LimitExceeded);
    }
    ReadBudget budget(ReadLimits{});
    std::string keys;
    const auto stop = [&keys](MappedBytes key, MappedBytes) { keys = copy(key); return false; };
    MDBXC_TEST_ASSERT(rows.scan_from(bytes("p:2"), budget, stop, txn, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "p:2");
    MDBXC_TEST_ASSERT(rows.scan_from(bytes("p:2"), budget, stop, txn, true, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "p:1");
    MDBXC_TEST_ASSERT(rows.scan_from(bytes("p:1"), budget, stop, txn, false, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "p:2");
    MDBXC_TEST_ASSERT(rows.scan_from(bytes("p:3"), budget, stop, txn, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "p:2");
    MDBXC_TEST_ASSERT(rows.scan_from(bytes("p:3"), budget, stop, txn) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "z");
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("\xff\xff"), budget, stop, txn, true) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == "\xff\xff\xff");
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("never"), budget, stop, txn) == ReadStatus::Complete);
    unsigned calls = 0;
    const auto visit = [&calls](MappedBytes) { ++calls; return true; };
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("absent"), budget, visit, txn) == ReadStatus::NotFound);
    limits.max_bytes = 4;
    ReadBudget too_small(limits);
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("p:1"), too_small, visit, txn) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(too_small.exhausted() && calls == 0 && too_small.usage().bytes == 0);
    limits.max_bytes = 5;
    ReadBudget exact(limits);
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("p:1"), exact, visit, txn) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("p:2"), exact, visit, txn) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(exact.usage().bytes == 5 && calls == 1);
    txn.commit();
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("z"), budget, visit, txn) == ReadStatus::InvalidTransaction);
    txn.begin();
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("z"), budget, visit, txn) == ReadStatus::Complete);
}

void prefix_pages(const Table& rows, const Transaction& txn, bool reverse) {
    const std::string first = reverse ? "p:2" : "p:1";
    const std::string last = reverse ? "p:1" : "p:2";
    std::string keys;
    const auto append = [&keys](MappedBytes key, MappedBytes) { keys += copy(key); return true; };
    const auto stop = [&keys](MappedBytes key, MappedBytes) { keys += copy(key); return false; };
    ReadLimits limits;
    limits.max_records = 2;
    limits.max_bytes = 8;
    limits.max_key_bytes = 3;
    limits.max_value_bytes = 1;
    limits.max_probes = 3;

    // Two full pages in one budget, then one lookahead into an oversized neighbor.
    ReadBudget pages(limits);
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), pages, stop, txn, reverse) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == first);
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes(first), pages, stop, txn, reverse, true)
                      == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(keys == first + last);
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes(last), pages, append, txn, reverse, true)
                      == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(keys == first + last && !pages.exhausted() && pages.usage().probes == 3 &&
                      pages.usage().records == 2 && pages.usage().bytes == 8);

    // Check each per-row limit independently. The unbounded API still sees the neighbor.
    for (bool check_key : {false, true}) {
        ReadLimits cap;
        if (check_key) cap.max_key_bytes = 3;
        else cap.max_value_bytes = 1;
        ReadBudget budget(cap);
        keys.clear();
        MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes(last), budget, append, txn, reverse, true)
                          == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(keys.empty() && budget.usage().probes == 1 && budget.usage().records == 0 &&
                          budget.usage().bytes == 0 && !budget.exhausted());
        MDBXC_TEST_ASSERT(rows.scan_from(bytes(last), budget, append, txn, reverse, true)
                          == ReadStatus::LimitExceeded);
        MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes(last), budget, append, txn, reverse, true)
                          == ReadStatus::LimitExceeded);
        MDBXC_TEST_ASSERT(budget.exhausted() && budget.usage().probes == 2 && keys.empty());
    }

    // Exclusive only skips an equal key, never the nearest key on a miss.
    for (bool exclusive : {false, true}) {
        ReadBudget hit(limits);
        keys.clear();
        MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes(first), hit, append, txn, reverse, exclusive)
                          == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(keys == (exclusive ? last : first + last));
        ReadBudget missing(ReadLimits{});
        keys.clear();
        MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes("p:15"), missing, append, txn, reverse, exclusive)
                          == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(keys == last && missing.usage().probes == 2);
    }

    // Missing the boundary probe, or hitting a real limit inside the prefix, is still a refusal.
    const auto refused = [&rows, &txn, &first, &append, &keys, reverse](
                             ReadLimits tight, const std::string& expected, std::size_t records) {
        ReadBudget budget(tight);
        keys.clear();
        MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes(first), budget, append, txn, reverse)
                          == ReadStatus::LimitExceeded);
        MDBXC_TEST_ASSERT(keys == expected);
        MDBXC_TEST_ASSERT(budget.exhausted() && budget.usage().probes == 2 &&
                          budget.usage().records == records && budget.usage().bytes == 4 * records);
    };
    ReadLimits probes = limits, records = limits, bytes_limit = limits;
    probes.max_probes = 2;
    records.max_records = 1;
    bytes_limit.max_bytes = 7;
    refused(probes, first + last, 2);
    refused(records, first, 1);
    refused(bytes_limit, first, 1);
}

void bounded_prefix_continuation(const std::shared_ptr<Connection>& conn) {
    const std::string binary("\0\xff", 2);
    {
        auto write = conn->transaction();
        ByteKV::create_only(conn, "pages", write, {{binary, "0"}, {binary + "1", "1"},
            {"o:large", "oversize"}, {"p:1", "a"}, {"p:2", "b"}, {"q:large", "oversize"}});
        write.commit();
    }
    Table ordinary(conn, "pages", MDBX_DB_DEFAULTS);
    auto txn = conn->transaction(TransactionMode::READ_ONLY);
    auto rows = ByteKV::open_existing(conn, "pages", txn);
    prefix_pages(rows, txn, false);
    prefix_pages(rows, txn, true);

    std::string keys;
    const auto append = [&keys](MappedBytes key, MappedBytes) { keys += copy(key); return true; };
    ReadBudget budget(ReadLimits{});
    const auto try_scan = [&rows, &budget, &append, &txn](MappedBytes prefix, MappedBytes from) {
        return rows.scan_prefix(prefix, from, budget, append, txn);
    };
    // Check bounded inputs before comparing data, even if the last byte differs.
    const std::string oversized(1024 * 1024, 'x');
    std::string candidate = oversized;
    for (char last : {'x', 'y'}) {
        candidate.back() = last;
        ReadLimits limits;
        limits.max_key_bytes = 16;
        ReadBudget capped(limits);
        MDBXC_TEST_ASSERT(rows.scan_prefix(bytes(oversized), bytes(candidate), capped, append, txn)
                          == ReadStatus::LimitExceeded);
        MDBXC_TEST_ASSERT(capped.exhausted() && capped.usage().probes == 0 && keys.empty());
        bool too_long = false;
        try { try_scan(bytes(oversized), bytes(candidate)); }
        catch (const std::length_error&) { too_long = true; }
        MDBXC_TEST_ASSERT(too_long && !budget.exhausted() && budget.usage().probes == 0 && keys.empty());
    }
    invalid([&try_scan] { try_scan(bytes("p:"), bytes("q:1")); });
    invalid([&try_scan] { try_scan(bytes("p:"), bytes("p")); });
    invalid([&try_scan] { try_scan(bytes("p:"), MappedBytes{}); });
    invalid([&try_scan] { try_scan(MappedBytes{nullptr, 1}, bytes("p:1")); });
    invalid([&try_scan] { try_scan(bytes("p:"), MappedBytes{nullptr, 3}); });
    {
        Config config;
        config.pathname = "data/foreign-prefix.mdbx";
        const auto other = Connection::create(config);
        auto foreign = other->transaction(TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes("p:1"), budget, append, foreign)
                          == ReadStatus::InvalidTransaction);
    }
    MDBXC_TEST_ASSERT(ordinary.scan_prefix(bytes("p:"), bytes("p:1"), budget, append, txn)
                      == ReadStatus::IncompatibleTable);
    MDBXC_TEST_ASSERT(keys.empty() && budget.usage().probes == 0 && !budget.exhausted());
    MDBXC_TEST_ASSERT(try_scan(bytes(binary), bytes(binary)) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(keys == binary + binary + "1");
    keys.clear();
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes(binary), bytes(binary), budget, append, txn, false, true)
                      == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(keys == binary + "1");
    for (bool reverse : {false, true}) {
        std::string expected;
        const auto collect = [&expected](MappedBytes key, MappedBytes) { expected += copy(key); return true; };
        keys.clear();
        MDBXC_TEST_ASSERT(rows.scan_from({}, budget, collect, txn, reverse) == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(rows.scan_prefix({}, {}, budget, append, txn, reverse) == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(keys == expected);
        MDBXC_TEST_ASSERT(reverse ? keys.empty() : !keys.empty());
    }

    ReadLimits cap;
    cap.max_key_bytes = 2;
    ReadBudget tight(cap);
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes("p:1"), tight, append, txn) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(tight.exhausted() && tight.usage().probes == 0);
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), {}, tight, append, txn) == ReadStatus::LimitExceeded);
    txn.commit();
    MDBXC_TEST_ASSERT(try_scan(bytes("p:"), bytes("p:1")) == ReadStatus::InvalidTransaction);
    MDBXC_TEST_ASSERT(try_scan(bytes("p:"), {}) == ReadStatus::InvalidTransaction);

    auto write = conn->transaction();
    MDBXC_TEST_ASSERT(rows.insert_bytes(bytes("p:3"), bytes("c"), write));
    keys.clear();
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes("p:2"), budget, append, write, false, true)
                      == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(keys == "p:3");
    write.rollback();
    txn.begin();
    keys.clear();
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("p:"), bytes("p:2"), budget, append, txn, false, true)
                      == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(keys.empty());
}

int reverse_order(const MDBX_val* left, const MDBX_val* right) noexcept {
    return mdbx_get_keycmp(MDBX_DB_DEFAULTS)(right, left);
}

enum class CreateEnd { Rollback, AbortOnly, Discard, CommitFailure };

void custom_after_failed_create(const std::shared_ptr<Connection>& conn, const std::string& name, CreateEnd method) {
    {
        auto write = conn->transaction();
        ByteKV::create_only(conn, name, write);
        if (method == CreateEnd::Rollback) write.rollback();
        if (method == CreateEnd::AbortOnly) {
            write.mark_uncommittable();
            MDBXC_TEST_ASSERT(!write.is_active_on_this_thread() && write.handle());
            bool failed = false;
            try { write.commit(); } catch (const MdbxException&) { failed = true; }
            MDBXC_TEST_ASSERT(failed && !write.is_active_on_this_thread());
        }
        if (method == CreateEnd::CommitFailure) {
            detail::fail_next_transaction_commit_for_test(MDBX_MAP_FULL);
            expect_code(MDBX_MAP_FULL, [&write] { write.commit(); });
            MDBXC_TEST_ASSERT(!write.handle());
        }
        // Discard leaves the active guard to abort on destruction.
    }
    auto write = conn->transaction();
    MDBXC_TEST_ASSERT(conn->inspect_table(name, write).status == TableStatus::Missing);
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
    invalid([&conn, &name, &write] { ByteKV::open_existing(conn, name, write); });
    write.commit();
    Table via_accede(conn, name, MDBX_DB_ACCEDE);
    Table ordinary(conn, name, MDBX_DB_DEFAULTS);
    via_accede.insert("a", "1");
    ordinary.insert("b", "2");
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(conn->inspect_table(name, read).status == TableStatus::FlagsMatch);
    expect_code(MDBX_INCOMPATIBLE, [&conn, &name, &read] { ByteKV::open_existing(conn, name, read); });
    for (const bool reverse : {false, true}) {
        ReadBudget budget(ReadLimits{});
        std::string keys;
        const auto append = [&keys](MappedBytes k, MappedBytes) { keys += copy(k); return true; };
        MDBXC_TEST_ASSERT(ordinary.scan_prefix(bytes("a"), bytes("a"), budget, append, read, reverse)
                          == ReadStatus::IncompatibleTable);
        MDBXC_TEST_ASSERT(!budget.exhausted() && budget.usage().probes == 0 && keys.empty());
        MDBXC_TEST_ASSERT(ordinary.scan_prefix(bytes("a"), budget, append, read, reverse) == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(keys == "a" && budget.usage().probes == 3);
        keys.clear();
        MDBXC_TEST_ASSERT(ordinary.scan_prefix({}, bytes("b"), budget, append, read, reverse)
                          == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(keys == (reverse ? "b" : "ba"));
    }
    MDBXC_TEST_ASSERT(ordinary.at("a", read) == "1");
    char a = 'a', b = 'b';
    MDBX_val ka{&a, 1}, kb{&b, 1};
    MDBXC_TEST_ASSERT(mdbx_cmp(read.handle(), dbi, &ka, &kb) > 0);
}

void aliases(const std::shared_ptr<Connection>& conn) {
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    auto rows = ByteKV::open_existing(conn, "rows", read);
    read.commit();
    conn->begin();
    auto stale = conn->current_txn();
    const auto old_id = stale->activation_id();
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
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("z"), budget, visit, *stale) == ReadStatus::InvalidTransaction);
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes("z"), budget, visit, *current) == ReadStatus::Complete);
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
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    const auto count = conn->named_table_count(read);
    const auto info = conn->inspect_table_for<std::uint64_t>("numbers", read);
    MDBXC_TEST_ASSERT(info.status == TableStatus::FlagsMatch && info.entries == 1);
    MDBXC_TEST_ASSERT(conn->inspect_table_for<std::string>("numbers", read).status == TableStatus::Incompatible);
    MDBXC_TEST_ASSERT(conn->inspect_table_for<std::string>("typed", read).status == TableStatus::FlagsMatch);
    MDBXC_TEST_ASSERT(conn->inspect_table_for<std::uint64_t>("absent", read).status == TableStatus::Missing);
    // Narrow integer tables match the catalog flags but not a strict 64-bit binding.
    MDBXC_TEST_ASSERT(conn->inspect_table_for<std::uint64_t>("narrow", read).status == TableStatus::FlagsMatch);
    MDBXC_TEST_ASSERT(conn->named_table_count(read) == count);
    MDBXC_TEST_ASSERT(ByteKV::open_existing(conn, "typed", read).count(read) == 1);
    expect_code(MDBX_INCOMPATIBLE, [&conn, &read] { ByteKV::open_existing(conn, "numbers", read); });
    expect_code(MDBX_INCOMPATIBLE, [&conn, &read] { UIntKV::open_existing(conn, "narrow", read); });
    auto numbers = UIntKV::open_existing(conn, "numbers", read);
    ReadBudget budget(ReadLimits{});
    std::string seen;
    const auto visit = [&seen](MappedBytes v) { seen = copy(v); };
    MDBXC_TEST_ASSERT(numbers.with_value_view(42, budget, visit, read) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(seen == "forty-two" && budget.usage().bytes == sizeof(std::uint64_t) + 9);
    MDBXC_TEST_ASSERT(numbers.with_value_view(43, budget, visit, read) == ReadStatus::NotFound);
}

void committed_profile(const std::shared_ptr<Connection>& conn) {
    auto old = conn->transaction(TransactionMode::READ_ONLY);
    Publication window;
    auto committed = window.native_commit.get_future();
    auto writer = std::async(std::launch::async, [&conn, &window] {
        auto txn = conn->transaction();
        ByteKV::create_only(conn, "fresh_profile", txn, {{"marker", "v1"}});
        ByteKV::create_only(conn, "fresh_rows", txn);
        checkpoint = &window;
        txn.commit();
        checkpoint = nullptr;
    });
    MDBXC_TEST_ASSERT(committed.wait_for(timeout) == std::future_status::ready);
    // The old snapshot must miss without waiting for local publication.
    expect_code(MDBX_NOTFOUND, [&conn, &old] { ByteKV::open_existing(conn, "fresh_profile", old); });
    expect_code(MDBX_NOTFOUND, [&conn, &old] { ByteKV::open_existing(conn, "fresh_rows", old); });
    old.commit();
    old.begin();
    // The renewed snapshot sees the name. Its wait lets the writer publish.
    checkpoint = &window;
    auto profile = ByteKV::open_existing(conn, "fresh_profile", old);
    checkpoint = nullptr;
    writer.get();
    MDBXC_TEST_ASSERT(window.observed_wait);
    MDBXC_TEST_ASSERT(profile.at("marker", old) == "v1");
    MDBXC_TEST_ASSERT(ByteKV::open_existing(conn, "fresh_rows", old).count(old) == 0);
    old.commit();
}

void shared_wrapper(const std::shared_ptr<Connection>& conn) {
    ByteKV mirror(conn, "mirror");
    KeyTable<std::uint64_t> ids(conn, "ids");
    auto setup = conn->transaction();
    ByteKV::create_only(conn, "shared", setup, {{"marker", "v1"}});
    mirror.insert_or_assign("marker", "v1", setup);
    MDBXC_TEST_ASSERT(ids.insert(1, setup));
    setup.commit();
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    auto rows = ByteKV::open_existing(conn, "shared", read);
    const auto check_mirror = [&mirror, &read](const char* expected) {
        const auto found = mirror.find("marker", read);
#       if __cplusplus >= 201703L
        MDBXC_TEST_ASSERT(found && *found == expected);
#       else
        MDBXC_TEST_ASSERT(found.first && found.second == expected);
#       endif
    };
    std::promise<void> scanning;
    auto started = scanning.get_future();
    auto writer = std::async(std::launch::async, [&conn, &rows, &mirror, &ids, &started] {
        MDBXC_TEST_ASSERT(started.wait_for(timeout) == std::future_status::ready);
        auto write = conn->transaction();
        rows.insert_or_assign("marker", "v2", write);
        MDBXC_TEST_ASSERT(rows.insert("more", "new", write));
        mirror.insert_or_assign("marker", "v2", write);
        MDBXC_TEST_ASSERT(ids.insert(2, write));
        write.commit();
    });
    // Keep a live cursor and borrowed bytes across a commit on the same wrapper.
    ReadBudget budget(ReadLimits{});
    const auto visit = [&scanning, &writer](MappedBytes key, MappedBytes value) {
        scanning.set_value();
        MDBXC_TEST_ASSERT(writer.wait_for(timeout) == std::future_status::ready);
        writer.get();
        MDBXC_TEST_ASSERT(copy(key) == "marker" && copy(value) == "v1");
        return true;
    };
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("m"), budget, visit, read) == ReadStatus::Complete);
    std::string tail;
    const auto collect = [&tail](MappedBytes key, MappedBytes) { tail += copy(key); return true; };
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("m"), bytes("marker"), budget, collect, read, false, true)
                      == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(tail.empty());
    MDBXC_TEST_ASSERT(rows.at("marker", read) == "v1" && !rows.contains("more", read));
    check_mirror("v1");
    MDBXC_TEST_ASSERT(ids.count(read) == 1 && !ids.contains(2, read));
    read.commit();
    read.begin();
    MDBXC_TEST_ASSERT(rows.at("marker", read) == "v2" && rows.at("more", read) == "new");
    MDBXC_TEST_ASSERT(rows.scan_prefix(bytes("m"), bytes("marker"), budget, collect, read, false, true)
                      == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(tail == "more");
    check_mirror("v2");
    std::vector<std::uint64_t> keys;
    MDBXC_TEST_ASSERT(ids.for_each_range(1, 2, [&keys](std::uint64_t key) {
        keys.push_back(key);
        return true;
    }, read));
    MDBXC_TEST_ASSERT(keys.size() == 2 && keys[0] == 1 && keys[1] == 2);
}

void accede(Config config) {
    using Ordered = KeyOrderedMultiValueTable<std::uint32_t, std::string>;
    const std::vector<std::string> expected{"first", "second"};
    {
        auto conn = Connection::create(config);
        Ordered ordered(conn, "ordered");
        for (const auto& value : expected) ordered.append(5, value);
        MDBXC_TEST_ASSERT(Ordered(conn, "ordered", MDBX_DB_ACCEDE).find(5) == expected);
    }
    for (bool read_only : {false, true}) {
        config.read_only = read_only;
        auto conn = Connection::create(config);
        Ordered ordered(conn, "ordered", MDBX_DB_ACCEDE);
        MDBXC_TEST_ASSERT(ordered.find(5) == expected);
        MDBXC_TEST_ASSERT(Ordered(conn, "ordered", MDBX_DB_DEFAULTS).find(5) == expected);
        expect_code(MDBX_NOTFOUND, [&conn] { Ordered missing(conn, "absent", MDBX_DB_ACCEDE); });
        invalid([&conn] {
            KeyOrderedMultiValueTable<std::uint64_t, std::string> wide(conn, "ordered", MDBX_DB_ACCEDE);
        });
        Table ordinary(conn, "typed", MDBX_DB_ACCEDE);
        invalid([&conn] {
            KeyOrderedMultiValueTable<std::string, std::string> plain(conn, "typed", MDBX_DB_ACCEDE);
        });
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(ordinary.at("key", read) == "value");
        MDBXC_TEST_ASSERT(ByteKV::open_existing(conn, "typed", read).at("key", read) == "value");
        expect_code(MDBX_INCOMPATIBLE, [&conn, &read] { ByteKV::open_existing(conn, "ordered", read); });
        invalid([&conn, &read] { conn->inspect_table("ordered", read, MDBX_DB_ACCEDE); });
    }
}

void reconnect_reordered(Config config) {
    config.pathname = "data/reordered.mdbx";
    auto conn = Connection::create(config);
    Table a(conn, "A"), b(conn, "B");
    a.insert("id", "A");
    b.insert("id", "B");
    auto completed = conn->transaction();
    completed.commit();
    auto moved = std::move(completed);
    bool moved_from_refused = false;
    try { completed.begin(); } catch (const std::logic_error&) { moved_from_refused = true; }
    MDBXC_TEST_ASSERT(moved_from_refused && !completed.handle());
    moved.begin();
    moved.rollback();
    conn->begin();
    auto manual = conn->current_txn();
    conn->commit();
    TableSequence ids(a);
    auto strict = [conn] {
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        return Table::open_existing(conn, "A", read);
    }();
    conn->connect(); // An idempotent connect must not invalidate live tables.
    {
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        expect_code(MDBX_BUSY, [&conn] { conn->disconnect(); });
        MDBXC_TEST_ASSERT(strict.at("id", read) == "A" && ids.current(read) == 0);
    }

    conn->disconnect();
    MDBXC_TEST_ASSERT(!a.is_connected() && !strict.is_connected());
    invalid([&moved] { moved.begin(); });
    a.connect(); // Reopens the connection, not this table's DBI.
    MDBXC_TEST_ASSERT(conn->is_connected() && !a.is_connected());
    invalid([&moved] { moved.begin(); });
    invalid([&manual] { manual->begin(); });
    Table fresh_b(conn, "B", MDBX_DB_DEFAULTS), fresh_a(conn, "A", MDBX_DB_DEFAULTS);
    MDBXC_TEST_ASSERT(fresh_a.is_connected() && !a.is_connected() && !strict.is_connected());
    invalid([&a] { a.at("id"); });
    invalid([&b] { b.erase("id"); });
    invalid([&a] { a.begin(); });
    invalid([&a] { a.disconnect(); });
    bool called = false;
    invalid([&strict, &called] { strict.execute_in_transaction([&called] { called = true; }); });
    ReadBudget budget(ReadLimits{});
    std::string out;
    MDBXC_TEST_ASSERT(strict.find_bounded("id", out, budget) == ReadStatus::InvalidTransaction);
    MDBXC_TEST_ASSERT(!called && out.empty() && budget.usage().probes == 0);
    {
        auto write = conn->transaction();
        invalid([&strict, &write] { strict.at("id", write); });
        invalid([&a, &write] { a.insert_or_assign("id", "wrong", write.handle()); });
        invalid([&strict, &write] { strict.store_bytes(bytes("id"), bytes("wrong"), write); });
        invalid([&ids, &write] { ids.next(write.handle()); });
        const auto visit = [&called](MappedBytes) { called = true; return true; };
        MDBXC_TEST_ASSERT(strict.with_bytes(bytes("id"), budget, visit, write) == ReadStatus::InvalidTransaction);
        MDBXC_TEST_ASSERT(!called && budget.usage().probes == 0);
        MDBXC_TEST_ASSERT(TableSequence(fresh_b).current(write) == 0);
        write.commit();
    }
    conn->begin();
    invalid([&a] { a.clear(); });
    invalid([&a] { a.commit(); });
    invalid([&a] { a.rollback(); });
    conn->commit();
    MDBXC_TEST_ASSERT(fresh_a.at("id") == "A" && fresh_b.at("id") == "B");

    conn->shutdown();
    config.read_only = true;
    conn->connect(config);
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    invalid([&fresh_b, &read] { fresh_b.at("id", read); });
    invalid([&a, &read] { a.at("id", read); });
    MDBXC_TEST_ASSERT(Table::open_existing(conn, "A", read).at("id", read) == "A");
}

void terminal_close_error(const Config& config) {
    auto conn = Connection::create(config);
    Table stale(conn, "typed", MDBX_DB_DEFAULTS);
    auto writer = conn->transaction();
    writer.commit();
    report_close_error = true;
    expect_code(MDBX_EIO, [&conn] { conn->disconnect(); });
    report_close_error = false;
    MDBXC_TEST_ASSERT(!conn->is_connected() && !stale.is_connected());
    conn->connect();
    Table fresh(conn, "typed", MDBX_DB_DEFAULTS);
    invalid([&writer] { writer.begin(); });
    invalid([&stale] { stale.at("key"); });
    MDBXC_TEST_ASSERT(fresh.at("key") == "value");
}

void reconnect_without_tracking(const Config& config) {
    auto conn = Connection::create(config);
    {
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(ByteKV::open_existing(conn, "typed", read).at("key", read) == "value");
    }
    // Same connection object, name and possibly DBI number, but no previous proof.
    conn->disconnect();
    conn->connect();
    {
        Table ordinary(conn, "typed");
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        expect_code(MDBX_INCOMPATIBLE, [&conn, &read] { ByteKV::open_existing(conn, "typed", read); });
        MDBXC_TEST_ASSERT(ordinary.at("key", read) == "value");
    }
    conn->disconnect();
    conn->connect();
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(ByteKV::open_existing(conn, "typed", read).at("key", read) == "value");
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
            auto rows = ByteKV::open_existing(conn, "typed", txn);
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
    config.max_dbs = 24;
    config.track_table_bindings = true;
    {
        const auto conn = mdbxc::Connection::create(config);
        publication(conn);
        seek(conn);
        bounded_prefix_continuation(conn);
        aliases(conn);
        provenance(conn);
        committed_profile(conn);
        shared_wrapper(conn);
        custom_after_failed_create(conn, "rolled-back", CreateEnd::Rollback);
        custom_after_failed_create(conn, "failed", CreateEnd::AbortOnly);
        custom_after_failed_create(conn, "discarded", CreateEnd::Discard);
        custom_after_failed_create(conn, "terminal", CreateEnd::CommitFailure);
    }
    accede(config);
    terminal_close_error(config);
    reconnect_reordered(config);
    config.read_only = true;
    seek(mdbxc::Connection::create(config));
    simultaneous_open(config);
    config.track_table_bindings = false;
    reconnect_without_tracking(config);
}
