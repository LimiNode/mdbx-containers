#include "test_assert.hpp"
#include <mdbx_containers/KeyValueTable.hpp>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace {

using mdbxc::MappedBytes;
using mdbxc::ReadBudget;
using mdbxc::ReadLimits;
using mdbxc::ReadStatus;
using mdbxc::TransactionMode;
using Table = mdbxc::KeyValueTable<std::string, std::string>;

struct DecodeProbe {
    static int calls;
    static DecodeProbe from_bytes(const void*, std::size_t) {
        ++calls;
        throw std::runtime_error("probe: malformed");
    }
};
int DecodeProbe::calls = 0;

int reverse_bytes(const MDBX_val* left, const MDBX_val* right) noexcept {
    return mdbx_get_keycmp(MDBX_DB_DEFAULTS)(right, left);
}

int one_byte(const MDBX_val* left, const MDBX_val* right) noexcept {
    if (!left->iov_len || !right->iov_len) {
        return static_cast<int>(left->iov_len != 0) - static_cast<int>(right->iov_len != 0);
    }
    return *static_cast<const unsigned char*>(left->iov_base) -
           *static_cast<const unsigned char*>(right->iov_base);
}

void first_range_access(Table& table, const std::string& begin, const std::string& end) {
    for (auto mode : {TransactionMode::READ_ONLY, TransactionMode::WRITABLE}) {
        for (bool inverted : {false, true}) {
            ReadLimits limits;
            limits.max_probes = inverted ? 0 : 3;
            ReadBudget budget(limits);
            std::vector<std::string> seen;
            const auto collect = [&seen](MappedBytes key, MappedBytes) {
                seen.emplace_back(reinterpret_cast<const char*>(key.data), key.size);
                return true;
            };
            auto txn = table.connection()->transaction(mode);
            const auto status = table.for_each_range_view(inverted ? end : begin, inverted ? begin : end,
                                                          budget, collect, txn);
            MDBXC_TEST_ASSERT(status == ReadStatus::Complete && !budget.exhausted());
            MDBXC_TEST_ASSERT(budget.usage().probes == limits.max_probes);
            MDBXC_TEST_ASSERT(budget.usage().records == seen.size());
            if (inverted) {
                MDBXC_TEST_ASSERT(seen.empty() && budget.usage().bytes == 0);
            } else {
                MDBXC_TEST_ASSERT(seen.size() == 2 && seen.front() == begin && seen.back() == end);
            }
            txn.rollback();
        }
    }
}

void custom_comparators(const std::shared_ptr<mdbxc::Connection>& conn) {
    {
        auto write = conn->transaction();
        MDBX_dbi dbi;
#       ifdef _MSC_VER
#           pragma warning(push)
#           pragma warning(disable: 4996)
#       elif defined(__GNUC__)
#           pragma GCC diagnostic push
#           pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#       endif
        mdbxc::check_mdbx(mdbx_dbi_open_ex(write.handle(), "descending", MDBX_CREATE, &dbi,
                                         reverse_bytes, nullptr), "Test custom comparator");
        mdbxc::check_mdbx(mdbx_dbi_open_ex(write.handle(), "equivalence", MDBX_CREATE, &dbi,
                                         one_byte, nullptr), "Test equal physical keys");
#       ifdef _MSC_VER
#           pragma warning(pop)
#       elif defined(__GNUC__)
#           pragma GCC diagnostic pop
#       endif
        write.commit();
    }
    Table descending(conn, "descending", MDBX_DB_DEFAULTS);
    descending.insert("part:a", "a");
    descending.insert("part:b", "b");
    descending.insert("z", "z");
    first_range_access(descending, "part:b", "part:a");
    std::string seen;
    const auto visit = [&seen](MappedBytes, MappedBytes value) {
        seen.append(reinterpret_cast<const char*>(value.data), value.size);
        return true;
    };
    ReadLimits caps;
    caps.max_bytes = 16;
    ReadBudget scan(caps);
    MDBXC_TEST_ASSERT(descending.for_each_prefix_view("part:", scan, visit) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(seen == "ba" && scan.usage().records == 3 && scan.usage().bytes == 16);
    caps.max_bytes = 15;
    ReadBudget short_by_one(caps);
    seen.clear();
    MDBXC_TEST_ASSERT(descending.for_each_prefix_view("part:", short_by_one, visit)
                      == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(seen == "b");

    Table equivalent(conn, "equivalence", MDBX_DB_DEFAULTS);
    equivalent.insert("long-key", "v");
    caps.max_key_bytes = 1;
    ReadBudget short_key(caps);
    std::string out;
    MDBXC_TEST_ASSERT(equivalent.find_bounded("l", out, short_key) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(out.empty() && short_key.usage().decoded_records == 0);
    caps.max_key_bytes = 8;
    caps.max_bytes = 9;
    ReadBudget stored_key(caps);
    MDBXC_TEST_ASSERT(equivalent.find_bounded("l", out, stored_key) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(stored_key.usage().bytes == 9 && out == "v");
}

void point(Table& table) {
    ReadLimits limits;
    limits.max_key_bytes = 3;
    limits.max_value_bytes = 2;
    limits.max_bytes = 8;
    limits.max_records = 2;
    ReadBudget budget(limits);
    std::string out("unchanged");
    auto txn = table.connection()->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(table.find_bounded("no", out, budget, txn) == ReadStatus::NotFound);
    MDBXC_TEST_ASSERT(out == "unchanged" && budget.usage().probes == 1);
    MDBXC_TEST_ASSERT(table.find_bounded("p:1", out, budget, txn) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(out.empty() && budget.usage().decoded_records == 1);
    bool called = false;
    const auto visit = [&called](MappedBytes value) {
        MDBXC_TEST_ASSERT(value.size == 2 && value.data[0] == 0 && value.data[1] == 255);
        called = true;
    };
    MDBXC_TEST_ASSERT(table.with_value_view("p:2", budget, visit, txn) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(called && budget.usage().records == 2 && budget.usage().bytes == 8);
    MDBXC_TEST_ASSERT(budget.usage().decoded_records == 1 && budget.usage().decoded_bytes == 0);
    called = false;
    MDBXC_TEST_ASSERT(table.with_value_view("p:2", budget, visit, txn) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(!called && budget.exhausted());
    MDBXC_TEST_ASSERT(table.find_bounded("no", out, budget, txn) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(budget.usage().probes == 4);
    ReadBudget over_key(limits);
    MDBXC_TEST_ASSERT(table.find_bounded("long", out, over_key, txn) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(over_key.usage().probes == 0);
    limits.max_probes = 1;
    ReadBudget misses(limits);
    MDBXC_TEST_ASSERT(table.find_bounded("no", out, misses, txn) == ReadStatus::NotFound);
    MDBXC_TEST_ASSERT(table.find_bounded("no", out, misses, txn) == ReadStatus::LimitExceeded);
    txn.commit();

    mdbxc::KeyValueTable<std::string, DecodeProbe> probe(table.connection(), table.dbi_name());
    ReadBudget oversized(limits);
    DecodeProbe decoded;
    MDBXC_TEST_ASSERT(probe.find_bounded("z", decoded, oversized) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(DecodeProbe::calls == 0 && oversized.usage().decoded_records == 0);
    ReadBudget admitted(limits);
    MDBXC_TEST_ASSERT(probe.find_bounded("p:2", decoded, admitted) == ReadStatus::MalformedValue);
    MDBXC_TEST_ASSERT(DecodeProbe::calls == 1 && admitted.usage().decoded_bytes == 2);
    mdbxc::KeyValueTable<std::string, std::uint32_t> fixed(table.connection(), table.dbi_name());
    ReadBudget bad_length(limits);
    std::uint32_t value = 123;
    MDBXC_TEST_ASSERT(fixed.find_bounded("p:2", value, bad_length) == ReadStatus::MalformedValue);
    MDBXC_TEST_ASSERT(value == 123);
}

void ranges(Table& table) {
    ReadLimits limits;
    limits.max_value_bytes = 2;
    limits.max_bytes = 8;
    std::vector<std::string> seen;
    const auto visit = [&seen](MappedBytes key, MappedBytes) {
        seen.emplace_back(reinterpret_cast<const char*>(key.data), key.size);
        return true;
    };
    ReadBudget exact(limits);
    MDBXC_TEST_ASSERT(table.for_each_range_view("p:1", "p:2", exact, visit) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(seen.size() == 2 && seen.front() == "p:1" && seen.back() == "p:2");
    MDBXC_TEST_ASSERT(exact.usage().records == 2 && exact.usage().probes == 3);
    MDBXC_TEST_ASSERT(exact.usage().bytes == 8 && exact.usage().decoded_records == 0);
    limits.max_bytes = 7;
    ReadBudget short_by_one(limits);
    seen.clear();
    MDBXC_TEST_ASSERT(table.for_each_range_view("p:1", "p:2", short_by_one, visit)
                      == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(seen.size() == 1 && short_by_one.usage().records == 1);
    ReadBudget early(limits);
    const auto stop = [](MappedBytes, MappedBytes) { return false; };
    MDBXC_TEST_ASSERT(table.for_each_prefix_view("", early, stop) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(early.usage().probes == 1 && early.usage().records == 1);
    MDBXC_TEST_ASSERT(table.for_each_range_view("z", "a", early, visit) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(early.usage().probes == 1);
    limits.max_bytes = SIZE_MAX;
    ReadBudget large(limits);
    seen.clear();
    MDBXC_TEST_ASSERT(table.for_each_prefix_view("p:", large, visit) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(seen.size() == 2 && large.usage().records == 2);
    limits.max_records = 1;
    ReadBudget mixed(limits);
    auto read = table.connection()->transaction(TransactionMode::READ_ONLY);
    std::string out;
    MDBXC_TEST_ASSERT(table.find_bounded("p:2", out, mixed, read) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(table.for_each_prefix_view("p", mixed, visit, read) == ReadStatus::LimitExceeded);
    MDBXC_TEST_ASSERT(mixed.usage().decoded_bytes == 2 && mixed.usage().bytes == 5);
}

void ownership(Table& table, mdbxc::Config config) {
    ReadBudget budget(ReadLimits{});
    const auto visit = [](MappedBytes) {};
    const auto conn = table.connection();
    config.pathname = "data/foreign.mdbx";
    auto other = mdbxc::Connection::create(config);
    auto foreign = other->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(table.with_value_view("z", budget, visit, foreign) == ReadStatus::InvalidTransaction);
    auto writer = conn->transaction();
    {
        ReadBudget write_budget(ReadLimits{});
        table.insert("own", "value", writer);
        std::string owned;
        MDBXC_TEST_ASSERT(table.find_bounded("own", owned, write_budget, writer) == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(owned == "value");
        const auto inspect = [&writer, &table](MappedBytes value) {
            int refused = 0;
            try { writer.commit(); } catch (const std::logic_error&) { ++refused; }
            try { writer.rollback(); } catch (const std::logic_error&) { ++refused; }
            try { table.insert("new", "value", writer); } catch (const std::logic_error&) { ++refused; }
            try { table.clear(); } catch (const std::logic_error&) { ++refused; }
            MDBXC_TEST_ASSERT(refused == 4 && value.size == 5 && value.data[0] == 'v');
        };
        MDBXC_TEST_ASSERT(table.with_value_view("own", write_budget, inspect, writer) == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(table.for_each_range_view("own", "own", write_budget,
            [&inspect](MappedBytes, MappedBytes v) { inspect(v); return false; }, writer) == ReadStatus::Stopped);
        MDBXC_TEST_ASSERT(table.with_value_view("new", write_budget, visit, writer) == ReadStatus::NotFound);
    }
    writer.rollback();
    MDBXC_TEST_ASSERT(table.with_value_view("z", budget, visit, writer) == ReadStatus::InvalidTransaction);
    {
        ReadBudget manual_budget(ReadLimits{});
        conn->begin();
        auto manual = conn->current_txn();
        const auto inspect = [&conn](MappedBytes) {
            int refused = 0;
            try { conn->commit(); } catch (const std::logic_error&) { ++refused; }
            try { conn->rollback(); } catch (const std::logic_error&) { ++refused; }
            MDBXC_TEST_ASSERT(refused == 2);
        };
        MDBXC_TEST_ASSERT(table.with_value_view("z", manual_budget, inspect, *manual) == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(conn->current_txn() == manual);
        MDBXC_TEST_ASSERT(table.with_value_view("own", manual_budget, visit, *manual) == ReadStatus::NotFound);
        conn->rollback();
    }
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(table.with_value_view("z", budget, visit) == ReadStatus::InvalidTransaction);
    ReadStatus wrong_thread = ReadStatus::Complete;
    std::thread worker([&wrong_thread, &table, &budget, &visit, &read]() {
        wrong_thread = table.with_value_view("z", budget, visit, read);
    });
    worker.join();
    MDBXC_TEST_ASSERT(wrong_thread == ReadStatus::InvalidTransaction && budget.usage().probes == 0);
    const auto nested = [&table, &read, &budget, &visit](MappedBytes) {
        MDBXC_TEST_ASSERT(table.with_value_view("z", budget, visit, read) == ReadStatus::InvalidTransaction);
    };
    MDBXC_TEST_ASSERT(table.with_value_view("z", budget, nested, read) == ReadStatus::Complete);
    int calls = 0;
    const auto renew = [&read, &calls](MappedBytes, MappedBytes) {
        try { read.commit(); } catch (const std::logic_error&) { ++calls; }
        return false;
    };
    MDBXC_TEST_ASSERT(table.for_each_prefix_view("", budget, renew, read) == ReadStatus::Stopped);
    MDBXC_TEST_ASSERT(calls == 1);
    const auto fail = [](MappedBytes, MappedBytes) -> bool { throw std::logic_error("visitor"); };
    bool caught = false;
    try {
        table.for_each_prefix_view("", budget, fail, read);
    } catch (const std::logic_error&) {
        caught = true;
    }
    MDBXC_TEST_ASSERT(caught && table.with_value_view("z", budget, visit, read) == ReadStatus::Complete);
    read.rollback();
    MDBXC_TEST_ASSERT(table.with_value_view("z", budget, visit, read) == ReadStatus::InvalidTransaction);
    MDBXC_TEST_ASSERT(table.with_value_view("z", budget, visit) == ReadStatus::Complete);
}

} // namespace

int main() {
    mdbxc::Config config;
    config.no_subdir = true;
    config.relative_to_exe = false;
    config.max_dbs = 8;
    config.pathname = "data/bounded.mdbx";
    {
        Table table(config, "bounded");
        table.insert("p:1", "");
        table.insert("p:2", std::string("\0\xff", 2));
        table.insert("z", std::string(1024 * 1024, 'x'));
        first_range_access(table, "p:1", "p:2");
        point(table);
        ranges(table);
        ownership(table, config);
        custom_comparators(table.connection());
        ReadBudget budget(ReadLimits{});
        Table duplicates(table.connection(), "duplicates", MDBX_CREATE | MDBX_DUPSORT);
        std::string out;
        MDBXC_TEST_ASSERT(duplicates.find_bounded("a", out, budget) == ReadStatus::IncompatibleTable);
        mdbxc::KeyValueTable<int, int> numeric(table.connection(), "numeric");
        numeric.insert(256, 1);
        numeric.insert(2, 2);
        const auto count = [](MappedBytes, MappedBytes) { return true; };
        MDBXC_TEST_ASSERT(numeric.for_each_prefix_view(2, budget, count) == ReadStatus::IncompatibleTable);
        MDBXC_TEST_ASSERT(numeric.for_each_range_view(2, 256, budget, count) == ReadStatus::Complete);
        MDBXC_TEST_ASSERT(budget.usage().records == 2);
    }
    config.read_only = true;
    Table reopened(config, "bounded");
    ranges(reopened);
}
