#include "test_assert.hpp"
#include <mdbx.h>
#include <cstdint>
#include <limits>
#include <map>
#include <new>
#include <string>
#include <type_traits>
#include <vector>

namespace probe {

// This translation unit intercepts only the indicated second native call.
// Do not mark the transaction broken here: the wrapper must do that itself.
enum class Fault { None, Duplicate, Allocation, DeleteIndex, ClearIndex };
Fault pending = Fault::None;
MDBX_dbi target = 0;
unsigned changes = 0;

void arm(Fault fault, MDBX_dbi dbi) {
    pending = fault;
    target = dbi;
    changes = 0;
}

int record(int rc) {
    if (pending != Fault::None && rc == MDBX_SUCCESS) ++changes;
    return rc;
}

int put(MDBX_txn* txn, MDBX_dbi dbi, const MDBX_val* key, MDBX_val* value, MDBX_put_flags_t flags) {
    if (target == dbi && flags == MDBX_NODUPDATA &&
        (pending == Fault::Duplicate || pending == Fault::Allocation)) {
        const auto fault = pending;
        pending = Fault::None;
        if (fault == Fault::Allocation) throw std::bad_alloc();
        return MDBX_MAP_FULL;
    }
    return record(mdbx_put(txn, dbi, key, value, flags));
}

int erase(MDBX_txn* txn, MDBX_dbi dbi, const MDBX_val* key, const MDBX_val* value) {
    if (target == dbi && pending == Fault::DeleteIndex) {
        pending = Fault::None;
        return MDBX_NOTFOUND;
    }
    return record(mdbx_del(txn, dbi, key, value));
}

int erase_current(MDBX_cursor* cursor, MDBX_put_flags_t flags) {
    return record(mdbx_cursor_del(cursor, flags));
}

int clear(MDBX_txn* txn, MDBX_dbi dbi, bool remove) {
    if (target == dbi && pending == Fault::ClearIndex) {
        pending = Fault::None;
        return MDBX_EIO;
    }
    return record(mdbx_drop(txn, dbi, remove));
}

} // namespace probe

#include <mdbx_containers/common.hpp>
#define mdbx_put probe::put
#define mdbx_del probe::erase
#define mdbx_cursor_del probe::erase_current
#define mdbx_drop probe::clear
#include <mdbx_containers/HashedKeyValueStore.hpp>
#undef mdbx_drop
#undef mdbx_cursor_del
#undef mdbx_del
#undef mdbx_put
#include <mdbx_containers/KeyValueTable.hpp>
#if MDBXC_SYNC_ENABLED
#include <mdbx_containers/sync/capture.hpp>
#endif
#include "capture_fault.hpp"

namespace {

using namespace mdbxc;
using probe::Fault;
struct SameBucket {
    std::uint64_t operator()(ByteView) const noexcept { return 7; }
};
using Large = HashedKeyValueStore<std::string, std::string, SameBucket>;
using Small = HashedKeyValueStore<std::string, std::string, SameBucket, HashedStoreLayout::SmallValues>;
using Rows = std::map<std::string, std::string>;
using Batch = std::vector<std::pair<std::string, std::string>>;

template<class Error, class Fn>
void rejected(Fn fn) {
    bool refused = false;
    try { fn(); } catch (const Error&) { refused = true; }
    MDBXC_TEST_ASSERT(refused);
}

Config config(const std::string& path, int page_size = 4096) {
    Config cfg;
    cfg.pathname = path;
    cfg.page_size = page_size;
    cfg.max_dbs = 32;
    return cfg;
}

template<class Table>
MDBX_dbi duplicate_dbi(Table& table, const Transaction& txn) {
    const std::string name = table.dbi_name() + (std::is_same<Table, Large>::value ? "__hash_index" : "");
    MDBX_dbi dbi;
    check_mdbx(mdbx_dbi_open(txn.handle(), name.c_str(), MDBX_DUPSORT | MDBX_INTEGERKEY, &dbi),
               "Open native duplicate table");
    return dbi;
}

// Consult both the record scan and the collision bucket, and count physical
// index rows independently (a reachable record alone cannot prove bijection).
template<class Table>
void verify(Table& table, const Rows& expected) {
    auto txn = table.connection()->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(table.count(txn) == expected.size());
    MDBXC_TEST_ASSERT(table.retrieve_all(txn) == expected);
    for (const auto& entry : expected)
        MDBXC_TEST_ASSERT(table.contains(entry.first, txn) && table.at(entry.first, txn) == entry.second);
    MDBX_stat stat;
    check_mdbx(mdbx_dbi_stat(txn.handle(), duplicate_dbi(table, txn), &stat, sizeof(stat)), "Count duplicates");
    MDBXC_TEST_ASSERT(stat.ms_entries == expected.size());
    txn.commit();
}

void cannot_commit(Transaction& txn) {
    MDBXC_TEST_ASSERT(!txn.is_active_on_this_thread());
    rejected<MdbxException>([&txn] { txn.commit(); });
    if (txn.handle()) txn.rollback();
}

void layout_flags() {
    const auto conn = Connection::create(config("flags"));
    for (auto flag : {MDBX_DUPSORT, MDBX_INTEGERKEY}) {
        rejected<std::invalid_argument>([&conn, flag] {
            Large bad(conn, "large", SameBucket(), MDBX_CREATE | flag);
        });
    }
    for (auto flag : {MDBX_DUPFIXED, MDBX_DUPFIXED | MDBX_INTEGERDUP}) {
        rejected<std::invalid_argument>([&conn, flag] {
            Small bad(conn, "small", SameBucket(), MDBX_CREATE | flag);
        });
    }
    auto txn = conn->transaction(TransactionMode::READ_ONLY);
    for (const auto* name : {"large", "large__hash_index", "small"})
        MDBXC_TEST_ASSERT(conn->inspect_table(name, txn).status == TableStatus::Missing);
    txn.commit();
    Small good(conn, "small", SameBucket(), MDBX_CREATE | MDBX_DUPSORT | MDBX_INTEGERKEY | MDBX_REVERSEDUP);
    good.insert("a", "old");
    good.insert_or_assign("a", "longer");
    MDBXC_TEST_ASSERT(good.count() == 1 && good.at("a") == "longer");

    // ACCEDE can adopt the wrong flags for an existing records DBI.
    // Reject it before the base class binds any handle, including for
    // a valid records DBI paired with an incompatible index.
    BaseTable records(conn, "large", MDBX_CREATE);
    BaseTable index(conn, "large__hash_index", MDBX_CREATE);
    BaseTable correct_index(conn, "small__hash_index", MDBX_CREATE | MDBX_DUPSORT | MDBX_INTEGERKEY);
    rejected<std::invalid_argument>([&conn] {
        Large bad(conn, "small", SameBucket(), MDBX_DB_ACCEDE);
    });
    rejected<std::invalid_argument>([&conn] {
        Large bad(conn, "large", SameBucket(), MDBX_DB_ACCEDE);
    });
    rejected<std::invalid_argument>([&conn] {
        Small bad(conn, "large", SameBucket(), MDBX_DB_ACCEDE);
    });
    rejected<MdbxException>([&conn] {
        Large bad(conn, "large", SameBucket(), MDBX_DB_DEFAULTS);
    });
    // On 0.13.12, zero flags can silently adopt an existing DUPSORT DBI.
    // An otherwise valid index must not hide an incompatible records table.
    rejected<MdbxException>([&conn] {
        Large bad(conn, "small", SameBucket(), MDBX_DB_DEFAULTS);
    });
    MDBXC_TEST_ASSERT(good.at("a") == "longer");
    Large created(conn, "correct");
    Large opened(conn, "correct", SameBucket(), MDBX_DB_DEFAULTS);
    MDBXC_TEST_ASSERT(created.insert("a", "ok") && opened.at("a") == "ok");
}

void packed_cap() {
    auto cfg = config("cap");
    cfg.max_dupsort_value_size = 12;
    {
        Small store(cfg, "rows");
        store.insert("A", "old");
        auto txn = store.connection()->transaction();
        rejected<std::length_error>([&store, &txn] { store.insert_or_assign("A", "long", txn); });
        txn.commit();
        verify(store, {{"A", "old"}});
    }
    for (int cap : {0, -1, -2}) {
        cfg.max_dupsort_value_size = cap;
        Small store(cfg, "rows");
        store.insert_or_assign("A", "long");
        verify(store, {{"A", "long"}});
    }
}

// An application cap smaller than the eight-byte ordinal cannot leave
// a record orphaned, including after the caller commits other valid work.
void index_limit(int page_size) {
    Config cfg = config("index-" + std::to_string(page_size), page_size);
    const Rows initial{{"A", "old"}, {"Z", "collision"}};
    {
        Large store(cfg, "rows");
        store.append(initial);
    }
    cfg.max_dupsort_value_size = 7;
    {
        Large store(cfg, "rows");
        rejected<std::length_error>([&store] { store.insert("B", "auto"); });
        auto txn = store.connection()->transaction();
        store.insert_or_assign("A", "kept", txn);
        rejected<std::length_error>([&store, &txn] { store.insert("B", "managed", txn); });
        rejected<std::length_error>([&store, &txn] { store.insert_or_assign("B", "raw", txn.handle()); });
        rejected<std::length_error>([&store] {
            const std::string missing = store["B"];
            (void)missing;
        });
        MDBXC_TEST_ASSERT(store.count(txn) == 2 && !store.contains("B", txn));
        txn.commit();

        auto bulk = store.connection()->transaction();
        rejected<std::length_error>([&store, &bulk] {
            store.append(Batch{{"A", "partial"}, {"B", "too large"}}, bulk);
        });
        cannot_commit(bulk);

        auto reconcile = store.connection()->transaction();
        rejected<std::length_error>([&store, &reconcile] {
            store.reconcile(Rows{{"A", "partial"}, {"B", "too large"}}, reconcile);
        });
        cannot_commit(reconcile);
    }
    cfg.max_dupsort_value_size = 8;
    Large reopened(cfg, "rows");
    verify(reopened, {{"A", "kept"}, {"Z", "collision"}});
    MDBXC_TEST_ASSERT(reopened.insert("B", "retry"));
    verify(reopened, {{"A", "kept"}, {"B", "retry"}, {"Z", "collision"}});
}

void packed_limit(int page_size) {
    Config cfg = config("packed-" + std::to_string(page_size), page_size);
    const Rows initial{{"A", "old"}, {"Z", "collision"}};
    {
        Small store(cfg, "rows");
        store.append(initial);
        auto txn = store.connection()->transaction();
        const auto info = store.connection()->inspect_environment(txn);
        MDBXC_TEST_ASSERT(info.page_size == static_cast<unsigned>(page_size));
        // A one-byte key plus the uint64 length field also count.
        const std::string boundary(info.max_dupsort_value_bytes - 9, 'a');
        const std::string oversized = boundary + 'b';
        rejected<std::length_error>([&store, &txn, &oversized] {
            store.insert_or_assign("A", oversized, txn);
        });
        rejected<std::length_error>([&store, &txn, &oversized] {
            store.insert("B", oversized, txn.handle());
        });
        rejected<std::length_error>([&store, &oversized] { store["A"] = oversized; });
        MDBXC_TEST_ASSERT(store.at("A", txn) == "old" && !store.contains("B", txn));
        txn.commit();
        verify(store, initial);

        auto bulk = store.connection()->transaction();
        rejected<std::length_error>([&store, &bulk, &oversized] {
            store.append(Rows{{"A", "partial"}, {"Z", oversized}}, bulk);
        });
        cannot_commit(bulk);

        auto reconcile = store.connection()->transaction();
        rejected<std::length_error>([&store, &reconcile, &oversized] {
            store.reconcile(Batch{{"A", "partial"}, {"Z", oversized}}, reconcile);
        });
        cannot_commit(reconcile);

        auto retry = store.connection()->transaction();
        store.insert_or_assign("A", boundary, retry);
        MDBXC_TEST_ASSERT(store.at("A", retry) == boundary && store.at("Z", retry) == "collision");
        retry.rollback();
    }
    Small reopened(cfg, "rows");
    verify(reopened, initial);
    reopened.insert_or_assign("A", "retry");
    verify(reopened, {{"A", "retry"}, {"Z", "collision"}});
}

template<class Table>
void allocation(const std::string& path) {
    Table store(config(path), "rows");
    const Rows initial{{"A", "old"}, {"Z", "collision"}};
    store.append(initial);
    const std::string payload(68, 'v');
    const Batch batch{{"A", "partial"}, {"Z", payload}};
    for (bool bulk : {false, true}) {
        auto txn = store.connection()->transaction();
        // Fail the actual vector allocation for 8 + one key byte + value.
        g_fault_size = 9 + payload.size();
        g_fault_remaining = 1;
        rejected<std::bad_alloc>([&store, &txn, &payload, &batch, bulk] {
            if (bulk) store.append(batch, txn);
            else store.insert_or_assign("Z", payload, txn);
        });
        MDBXC_TEST_ASSERT(g_fault_remaining == 0);
        if (bulk) cannot_commit(txn);
        else txn.commit();
        verify(store, initial);
    }
}

void interrupted_updates() {
    const Config cfg = config("interrupted");
    const Rows initial{{"A", "old"}, {"Z", "collision"}};
    {
        const auto conn = Connection::create(cfg);
        Large large(conn, "large");
        Small small(conn, "small");
        large.append(initial);
        small.append(initial);
        {
            auto txn = conn->transaction();
            probe::arm(Fault::Duplicate, duplicate_dbi(large, txn));
            rejected<MdbxException>([&large, &txn] { large.insert("B", "new", txn); });
            MDBXC_TEST_ASSERT(probe::pending == Fault::None && probe::changes == 1);
            cannot_commit(txn);
        }
        {
            auto txn = conn->transaction();
            probe::arm(Fault::Allocation, duplicate_dbi(small, txn));
            rejected<std::bad_alloc>([&small, &txn] { small.insert_or_assign("A", "new", txn); });
            MDBXC_TEST_ASSERT(probe::pending == Fault::None && probe::changes == 1);
            cannot_commit(txn);
        }
        for (auto fault : {Fault::ClearIndex, Fault::DeleteIndex}) {
            auto txn = conn->transaction();
            probe::arm(fault, duplicate_dbi(large, txn));
            rejected<std::runtime_error>([&large, &txn, fault] {
                if (fault == Fault::ClearIndex) large.clear(txn);
                else large.reconcile(Rows{}, txn);
            });
            MDBXC_TEST_ASSERT(probe::pending == Fault::None && probe::changes == 1);
            cannot_commit(txn);
        }
        {
            auto txn = conn->transaction(TransactionMode::READ_ONLY);
            const auto dbi = duplicate_dbi(large, txn);
            txn.commit();
            MDBX_txn* external = nullptr;
            check_mdbx(mdbx_txn_begin(conn->env_handle(), nullptr, MDBX_TXN_READWRITE, &external),
                       "Open unmanaged test writer");
            probe::arm(Fault::DeleteIndex, dbi);
            rejected<std::runtime_error>([&large, external] { large.erase("A", external); });
            MDBXC_TEST_ASSERT(probe::pending == Fault::None && probe::changes == 1);
            MDBXC_TEST_ASSERT(mdbx_txn_commit(external) != MDBX_SUCCESS);

            probe::arm(Fault::Duplicate, dbi);
            rejected<MdbxException>([&large] { large.insert("B", "auto"); });
            MDBXC_TEST_ASSERT(probe::pending == Fault::None && probe::changes == 1);
        }
        verify(large, initial);
        verify(small, initial);
    }
    const auto conn = Connection::create(cfg);
    Large large(conn, "large");
    Small small(conn, "small");
    verify(large, initial);
    verify(small, initial);
    MDBXC_TEST_ASSERT(large.insert("B", "retry"));
    small.insert_or_assign("A", "retry");
    MDBXC_TEST_ASSERT(large.at("B") == "retry" && small.at("A") == "retry");
}

void map_full() {
    auto cfg = config("capacity");
    cfg.size_lower = cfg.size_now = cfg.size_upper = 2 * 1024 * 1024;
    cfg.growth_step = cfg.shrink_threshold = 0;
    const Rows initial{{"A", "old"}, {"Z", "collision"}};
    {
        Large store(cfg, "rows");
        store.append(initial);
        auto txn = store.connection()->transaction();
        const Batch writes{{"A", "partial"}, {"B", std::string(3 * 1024 * 1024, 'x')}};
        bool refused = false;
        try { store.append(writes, txn); }
        catch (const MdbxException& error) { refused = error.error_code() == MDBX_MAP_FULL; }
        MDBXC_TEST_ASSERT(refused);
        cannot_commit(txn);
    }
    Large reopened(cfg, "rows");
    verify(reopened, initial);
    MDBXC_TEST_ASSERT(reopened.insert("B", "retry"));
}

#if MDBXC_SYNC_ENABLED
void capture() {
    const auto cfg = config("captured");
    const sync::NodeId origin = {{2}};
    using Map = KeyValueTable<std::string, std::string>;
    {
        const auto conn = Connection::create(cfg);
        Large store(conn, "rows");
        Map other(conn, "other");
        {
            auto txn = conn->transaction();
            sync::MetaStore meta(conn->env_handle());
            meta.open(txn.handle());
            meta.set_node_id(txn.handle(), origin);
            txn.commit();
        }
        sync::ThreadLocalChangeAccumulator sink(conn);
        sync::SyncCaptureScope scope(conn, sink);
        auto txn = conn->transaction();
        other.insert_or_assign("pending", "must roll back", txn);
        probe::arm(Fault::Duplicate, duplicate_dbi(store, txn));
        rejected<MdbxException>([&store, &txn] { store.insert("B", "new", txn); });
        MDBXC_TEST_ASSERT(probe::pending == Fault::None && probe::changes == 1);
        cannot_commit(txn);
        other.insert_or_assign("after", "kept");
    }
    const auto conn = Connection::create(cfg);
    Large store(conn, "rows");
    Map other(conn, "other");
    verify(store, {});
    auto txn = conn->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(!other.contains("pending", txn) && other.at("after", txn) == "kept");
    sync::ChangeLogStore log(conn->env_handle());
    log.open(txn.handle());
    std::vector<std::uint8_t> batch;
    MDBXC_TEST_ASSERT(log.get(txn.handle(), origin, 1, batch) && !log.contains(txn.handle(), origin, 2));
    const auto decoded = sync::ChangeBatchCodec::decode_exact(batch);
    MDBXC_TEST_ASSERT(decoded.ops.size() == 1);
    const auto& op = decoded.ops.front();
    MDBXC_TEST_ASSERT(std::string(op.storage_key.begin(), op.storage_key.end()) == "after");
    txn.commit();
}
#endif

} // namespace

int main() {
    layout_flags();
    packed_cap();
    for (int page_size : {1024, 4096, 8192}) {
        index_limit(page_size);
        packed_limit(page_size);
    }
    allocation<Large>("allocate-large");
    allocation<Small>("allocate-small");
    interrupted_updates();
    map_full();
#if MDBXC_SYNC_ENABLED
    capture();
#endif
}
