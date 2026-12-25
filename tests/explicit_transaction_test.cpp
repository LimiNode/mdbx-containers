#include "test_assert.hpp"

#include <mdbx_containers/AnyValueTable.hpp>
#include <mdbx_containers/HashedKeyValueStore.hpp>
#include <mdbx_containers/KeyMultiValueTable.hpp>
#include <mdbx_containers/KeyOrderedMultiValueTable.hpp>
#include <mdbx_containers/KeyTable.hpp>
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/MetadataTable.hpp>
#include <mdbx_containers/SequenceTable.hpp>
#include <mdbx_containers/TableSequence.hpp>
#include <mdbx_containers/ValueTable.hpp>

#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using mdbxc::Transaction;
using mdbxc::TransactionMode;

template<class Fn>
bool rejects(Fn operation) {
    try {
        operation();
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

struct Tables {
    mdbxc::KeyValueTable<int, int> kv;
    mdbxc::TableSequence ids;
    mdbxc::KeyTable<int> keys;
    mdbxc::ValueTable<int> value;
    mdbxc::SequenceTable<int> sequence;
    mdbxc::AnyValueTable<int> any;
    mdbxc::MetadataTable meta;
    mdbxc::KeyMultiValueTable<int, std::string> multi;
    mdbxc::KeyOrderedMultiValueTable<int, std::string> ordered;
    mdbxc::HashedKeyValueStore<std::string, int> large;
    mdbxc::HashedKeyValueStore<std::string, int, mdbxc::XXH3Hasher,
                              mdbxc::HashedStoreLayout::SmallValues> small;

    explicit Tables(const std::shared_ptr<mdbxc::Connection>& conn)
        : kv(conn, "kv"), ids(kv), keys(conn, "keys"), value(conn, "value"),
          sequence(conn, "sequence"), any(conn, "any"), meta(conn, "meta"),
          multi(conn, "multi"), ordered(conn, "ordered"),
          large(conn, "large"), small(conn, "small") {}

    void reject_writes(const Transaction& txn) {
        MDBXC_TEST_ASSERT(rejects([this, &txn] { kv.insert(2, 20, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { kv.erase(1, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { ids.reserve(2, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { keys.insert(2, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { value.set(2, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { sequence.set(2, 20, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { any.set(2, 20, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { meta.set_schema_version(2, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { multi.insert(2, "two", txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { ordered.append(2, "two", txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { large.insert("two", 2, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { small.insert_or_assign("two", 2, txn); }));

        bool called = false;
        MDBXC_TEST_ASSERT(rejects([this, &txn, &called] {
            kv.update(1, [&called](int&) { called = true; }, txn);
        }));
        MDBXC_TEST_ASSERT(!called);
        MDBXC_TEST_ASSERT(rejects([this, &txn] { sequence.append_many(std::vector<int>(), txn); }));
    }

    void reject_all(const Transaction& txn) {
        reject_writes(txn);
        MDBXC_TEST_ASSERT(rejects([this, &txn] { ids.current(txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { keys.min_key(txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { value.has_value(txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { sequence.count(txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { any.contains(2, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { meta.schema_version_or(0, txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { multi.count(txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { ordered.empty(txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { large.contains("two", txn); }));
        MDBXC_TEST_ASSERT(rejects([this, &txn] { small.count(txn); }));

        bool called = false;
        int out = -1;
        MDBXC_TEST_ASSERT(rejects([this, &txn, &called] {
            kv.for_each_range(1, 2, [&called](int, int) {
                called = true;
                return true;
            }, txn);
        }));
        MDBXC_TEST_ASSERT(rejects([this, &txn, &out] { kv.try_get(1, out, txn); }));
        mdbxc::ReadBudget budget(mdbxc::ReadLimits{});
        MDBXC_TEST_ASSERT(kv.find_bounded(1, out, budget, txn) ==
                          mdbxc::ReadStatus::InvalidTransaction);
        MDBXC_TEST_ASSERT(!called && out == -1 && budget.usage().probes == 0);
    }

    void check_committed() {
        auto txn = kv.connection()->transaction(TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(kv.count(txn) == 1 && kv.at(1, txn) == 10);
        MDBXC_TEST_ASSERT(ids.current(txn) == 0 && keys.empty(txn));
        MDBXC_TEST_ASSERT(value.empty(txn) && sequence.empty(txn));
        MDBXC_TEST_ASSERT(!any.contains(2, txn) && meta.schema_version_or(0, txn) == 0);
        MDBXC_TEST_ASSERT(multi.empty(txn) && ordered.empty(txn));
        MDBXC_TEST_ASSERT(large.empty(txn) && small.empty(txn));
        txn.commit();
    }
};

void exercise(Tables& tables, const std::shared_ptr<mdbxc::Connection>& other) {
    auto conn = tables.kv.connection();
    auto ended = conn->transaction();
    tables.kv.insert_or_assign(1, 10, ended);
    const auto first = ended.activation_id();
    ended.commit();
    MDBXC_TEST_ASSERT(ended.handle() == nullptr);
    tables.reject_all(ended);

    ended.begin();
    MDBXC_TEST_ASSERT(!ended.is_active(first));
    auto owner = std::move(ended);
    MDBXC_TEST_ASSERT(tables.kv.at(1, owner) == 10);
    // Moved-from guard must not silently reuse the destination's active writer.
    tables.reject_all(ended);
    tables.kv.insert_or_assign(3, 30, owner);
    MDBXC_TEST_ASSERT(tables.kv.at(3) == 30 && tables.ids.next(owner) == 1);
    owner.rollback();
    tables.reject_all(owner);

    // Implicit and raw-null work still belongs to the manual transaction.
    conn->begin();
    tables.reject_all(owner);
    tables.kv.insert_or_assign(3, 30);
    tables.kv.insert_or_assign(4, 40, nullptr);
    MDBXC_TEST_ASSERT(tables.kv.count() == 3);
    conn->rollback();
    tables.check_committed();

    tables.kv.insert_or_assign(4, 40, nullptr);
    MDBXC_TEST_ASSERT(tables.kv.at(4) == 40);
    conn->begin();
    tables.reject_all(owner);
    MDBXC_TEST_ASSERT(tables.kv.erase(4));
    conn->commit();
    tables.check_committed();

    auto reader = conn->transaction(TransactionMode::READ_ONLY);
    const auto reader_id = reader.activation_id();
    auto* const retained = reader.handle();
    tables.reject_writes(reader);
    MDBXC_TEST_ASSERT(tables.kv.at(1, reader) == 10);
    reader.commit();
    MDBXC_TEST_ASSERT(reader.handle() == retained && retained != nullptr);
    tables.reject_all(reader);
    reader.begin();
    MDBXC_TEST_ASSERT(!reader.is_active(reader_id) && tables.kv.at(1, reader) == 10);

    // Probe invalid use only: the owner stays idle until the probe has joined.
    std::exception_ptr failure;
    std::thread probe([&tables, &reader, &failure] {
        try {
            tables.reject_all(reader);
        } catch (...) {
            failure = std::current_exception();
        }
    });
    probe.join();
    if (failure) std::rethrow_exception(failure);
    MDBXC_TEST_ASSERT(tables.kv.at(1, reader) == 10);
    reader.rollback();
    MDBXC_TEST_ASSERT(reader.handle() == retained);
    tables.reject_all(reader);

    auto foreign = other->transaction();
    tables.reject_all(foreign);
    foreign.rollback();
    tables.check_committed();
}

} // namespace

int main() {
    mdbxc::Config cfg;
    cfg.pathname = "data/explicit-transaction.mdbx";
    cfg.max_dbs = 32;
    cfg.no_subdir = true;
    cfg.relative_to_exe = false;
    auto conn = mdbxc::Connection::create(cfg);
    Tables tables(conn);
    cfg.pathname = "data/explicit-other.mdbx";
    exercise(tables, mdbxc::Connection::create(cfg));
    conn->disconnect();
    conn->connect();
    Tables reopened(conn);
    // Same names and opening order: even identical DBI numbers are stale.
    {
        auto writer = conn->transaction();
        tables.reject_all(writer);
        MDBXC_TEST_ASSERT(rejects([&tables] { mdbxc::TableSequence stale(tables.kv); }));
        writer.commit();
    }
    reopened.check_committed();
}
