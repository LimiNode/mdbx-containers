#include <mdbx_containers/sync.hpp>

#include "capture_fault.hpp"
#include "test_assert.hpp"

#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using Connection = std::shared_ptr<mdbxc::Connection>;
using Rows = std::vector<std::pair<std::string, std::string>>;
using Snapshot = std::map<std::string, Rows>;

const mdbxc::sync::NodeId kOrigin{{1}};
const mdbxc::sync::DbId kDatabase{{2}};
const mdbxc::sync::DbId kDestination{{3}};
const mdbxc::sync::NodeId kReceiver{{4}};

mdbxc::Config config_for(const std::string& scenario) {
    mdbxc::Config cfg;
    cfg.pathname = scenario + ".mdbx";
    cfg.no_subdir = true;
    cfg.max_dbs = 32;
    cfg.page_size = 4096;
    return cfg;
}

std::string bytes(const MDBX_val& value) {
    return value.iov_len ? std::string(static_cast<const char*>(value.iov_base), value.iov_len)
                         : std::string();
}

int name_visitor(void* context, const MDBX_txn*, const MDBX_val* name,
                 MDBX_db_flags_t, const MDBX_stat*, MDBX_dbi) noexcept {
    try {
        static_cast<Snapshot*>(context)->emplace(bytes(*name), Rows());
        return MDBX_SUCCESS;
    } catch (...) {
        return MDBX_ENOMEM;
    }
}

// Compare the actual named DBIs and every physical row, including sidecars,
// sequence metadata, outbox, journal and changelog, without creating any DBI.
Snapshot snapshot(MDBX_txn* txn) {
    Snapshot data;
    MDBXC_TEST_ASSERT(mdbx_enumerate_tables(txn, name_visitor, &data) == MDBX_SUCCESS);
    for (auto& table : data) {
        MDBX_dbi dbi;
        MDBXC_TEST_ASSERT(mdbx_dbi_open(txn, table.first.c_str(), MDBX_DB_ACCEDE, &dbi) == MDBX_SUCCESS);
        mdbxc::detail::MdbxCursorGuard cursor;
        MDBXC_TEST_ASSERT(mdbx_cursor_open(txn, dbi, cursor.out()) == MDBX_SUCCESS);
        MDBX_val key, val;
        int rc = mdbx_cursor_get(cursor.get(), &key, &val, MDBX_FIRST);
        while (rc == MDBX_SUCCESS) {
            table.second.emplace_back(bytes(key), bytes(val));
            rc = mdbx_cursor_get(cursor.get(), &key, &val, MDBX_NEXT);
        }
        MDBXC_TEST_ASSERT(rc == MDBX_NOTFOUND);
    }
    return data;
}

Snapshot snapshot(const Connection& conn) {
    auto txn = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
    return snapshot(txn.handle());
}

class Failure : public std::exception {};

class FaultSink : public mdbxc::sync::ThreadLocalChangeAccumulator {
public:
    explicit FaultSink(const Connection& conn) : ThreadLocalChangeAccumulator(conn) {}

    void record_change_op(MDBX_txn* txn, const mdbxc::sync::ChangeOp& op) override {
        ThreadLocalChangeAccumulator::record_change_op(txn, op);
        if (++m_record_count == m_fail_record) throw Failure();
    }

    void flush_in_txn(MDBX_txn* txn) override {
        ++m_flush_count;
        ThreadLocalChangeAccumulator::flush_in_txn(txn);
        // The global batch and sequence are already in the write transaction.
        if (m_fail_flush) throw Failure();
    }

    unsigned m_record_count = 0;
    unsigned m_fail_record = 0;
    unsigned m_flush_count = 0;
    bool m_fail_flush = false;
};

void require_rejected(mdbxc::Transaction& txn) {
    try {
        txn.commit();
    } catch (const std::logic_error&) {
        return;
    }
    throw std::runtime_error("commit accepted after capture failed");
}

enum class Fault { Prepare, Before, Sink, Flush, Rollback };

struct Tables {
    explicit Tables(const Connection& conn)
        : m_map(conn, "pairs"), m_keys(conn, "keys"), m_value(conn, "value"),
          m_sequence(conn, "sequence"), m_metadata(conn, "metadata") {}

    mdbxc::KeyValueTable<std::string, std::string> m_map;
    mdbxc::KeyTable<std::string> m_keys;
    mdbxc::ValueTable<std::string> m_value;
    mdbxc::SequenceTable<std::string> m_sequence;
    mdbxc::MetadataTable m_metadata;
};

// Inject a precise allocation refusal or fail after staging in the real sink.
// The observer checks actual physical mutations, not only the exception type.
template<class Mutate>
void raw_fault(const Connection& conn, const Snapshot& before, FaultSink& sink,
               Fault fault, Mutate mutate, std::size_t size = 0, unsigned ordinal = 1) {
    auto txn = conn->transaction();
    const unsigned records = sink.m_record_count;
    const unsigned flushes = sink.m_flush_count;
    sink.m_fail_record = fault == Fault::Sink ? records + 1 : 0;
    sink.m_fail_flush = fault == Fault::Flush;
    g_fault_size = size;
    g_fault_remaining = size ? ordinal : 0;
    bool has_failed = false;
    try {
        mutate(txn);
        if (fault == Fault::Flush) txn.commit();
    } catch (const std::bad_alloc&) {
        MDBXC_TEST_ASSERT(size && g_fault_remaining == 0);
        has_failed = true;
    } catch (const Failure&) {
        MDBXC_TEST_ASSERT(!size);
        has_failed = true;
    }
    g_fault_remaining = 0;
    sink.m_fail_record = 0;
    sink.m_fail_flush = false;
    MDBXC_TEST_ASSERT(has_failed == (fault != Fault::Rollback));
    MDBXC_TEST_ASSERT((snapshot(txn.handle()) == before) == (fault == Fault::Before));
    if (fault == Fault::Before) {
        MDBXC_TEST_ASSERT(sink.m_record_count == records);
        txn.commit();
    } else {
        if (fault != Fault::Rollback) {
            require_rejected(txn);
            require_rejected(txn);
            MDBXC_TEST_ASSERT(sink.m_flush_count == flushes + (fault == Fault::Flush ? 1 : 0));
        }
        txn.rollback();
    }
    MDBXC_TEST_ASSERT(snapshot(conn) == before);
}

template<class Mutate>
void raw_common(const Connection& conn, const Snapshot& before, FaultSink& sink, Mutate mutate) {
    raw_fault(conn, before, sink, Fault::Sink, mutate);
    raw_fault(conn, before, sink, Fault::Flush, mutate);
    raw_fault(conn, before, sink, Fault::Rollback, mutate);
}

enum class Family { Map, Keys, Value, Sequence, Metadata };

void exercise_raw(const std::string& scenario, Family family) {
    const auto cfg = config_for(scenario);
    const std::string key(61, 'k');
    const std::string value(1531, 'v');
    Snapshot expected;
    {
        const auto conn = mdbxc::Connection::create(cfg);
        Tables tables(conn);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(kOrigin, kDatabase);
        FaultSink sink(conn);
        mdbxc::sync::SyncCaptureScope scope(conn, sink);
        {
            auto txn = conn->transaction();
            tables.m_map.insert(key, "old", txn);
            tables.m_keys.insert(key, txn);
            tables.m_value.set("old", txn);
            tables.m_sequence.append("old", txn);
            tables.m_metadata.set_string(key, "old", txn);
            txn.commit();
        }
        Snapshot before = snapshot(conn);
        MDBXC_TEST_ASSERT(before.at("_mdbxc_changelog").size() == 1);
        const std::string alternate(key.size(), 'a');
        const std::vector<std::string> group{"first", alternate};
        const std::vector<std::string> values{"first", value};
        using Txn = const mdbxc::Transaction&;
        switch (family) {
        case Family::Map:
            raw_fault(conn, before, sink, Fault::Before,
                      [&tables, &key](Txn t) { tables.m_map.erase_range(key, key, t); }, key.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &key, &value](Txn t) { tables.m_map.insert_or_assign(key, value, t); }, value.size());
            raw_common(conn, before, sink, [&tables](Txn t) { tables.m_map.clear(t); });
            break;
        case Family::Keys:
            raw_fault(conn, before, sink, Fault::Before,
                      [&tables, &key](Txn t) { tables.m_keys.erase_range(key, key, t); }, key.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &key](Txn t) { tables.m_keys.erase_range(key, key, t); }, key.size(), 2);
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &alternate](Txn t) { tables.m_keys.insert(alternate, t); }, key.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &key](Txn t) { tables.m_keys.erase(key, t); }, key.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &group](Txn t) { tables.m_keys.append(group, t); }, key.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &group](Txn t) { tables.m_keys.reconcile(group, t); }, key.size());
            raw_common(conn, before, sink, [&tables](Txn t) { tables.m_keys.clear(t); });
            break;
        case Family::Value:
            raw_fault(conn, before, sink, Fault::Before,
                      [&tables](Txn t) { tables.m_value.update([](std::string&) { throw Failure(); }, t); });
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &value](Txn t) { tables.m_value.set(value, t); }, value.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &value](Txn t) {
                          tables.m_value.update([&value](std::string& v) { v = value; }, t);
                      }, value.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables](Txn t) { tables.m_value.erase(t); }, sizeof(std::uint32_t));
            raw_common(conn, before, sink, [&tables](Txn t) { tables.m_value.clear(t); });
            tables.m_value.erase();
            before = snapshot(conn);
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &value](Txn t) { tables.m_value.insert(value, t); }, value.size());
            break;
        case Family::Sequence: {
            const auto max_id = (std::numeric_limits<std::uint64_t>::max)();
            tables.m_sequence.set(max_id, "overflow");
            auto txn = conn->transaction();
            bool is_overflow = false;
            try {
                tables.m_sequence.append(value, txn);
            } catch (const std::overflow_error&) {
                is_overflow = true;
            }
            MDBXC_TEST_ASSERT(is_overflow);
            tables.m_sequence.erase(max_id, txn);
            txn.commit();
            before = snapshot(conn);
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &value](Txn t) { tables.m_sequence.append(value, t); }, value.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &value](Txn t) { tables.m_sequence.set(0, value, t); }, value.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &values](Txn t) { tables.m_sequence.append_many(values, t); }, value.size());
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables](Txn t) { tables.m_sequence.erase(0, t); }, sizeof(std::uint64_t));
            raw_common(conn, before, sink, [&tables](Txn t) { tables.m_sequence.clear(t); });
            break;
        }
        case Family::Metadata:
            raw_fault(conn, before, sink, Fault::Before,
                      [&tables, &key, &value](Txn t) { tables.m_metadata.set_string(key, value, t); },
                      value.size() + 1);
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &key, &value](Txn t) { tables.m_metadata.set_string(key, value, t); },
                      value.size() + 1, 2);
            raw_fault(conn, before, sink, Fault::Prepare,
                      [&tables, &key](Txn t) { tables.m_metadata.erase(key, t); }, key.size());
            raw_common(conn, before, sink, [&tables, &key](Txn t) { tables.m_metadata.set_bool(key, true, t); });
            break;
        }
        tables.m_map.insert_or_assign("next", "committed");
        expected = snapshot(conn);
        const Rows& log = expected.at("_mdbxc_changelog");
        MDBXC_TEST_ASSERT(log.size() == before.at("_mdbxc_changelog").size() + 1);
        const auto& payload = log.back().second;
        const auto batch = mdbxc::sync::ChangeBatchCodec::decode_exact(
            std::vector<std::uint8_t>(payload.begin(), payload.end()));
        MDBXC_TEST_ASSERT(batch.ops.size() == 1 && batch.ops.front().dbi_name == "pairs");
        MDBXC_TEST_ASSERT(batch.seq == log.size());
    }
    MDBXC_TEST_ASSERT(snapshot(mdbxc::Connection::create(cfg)) == expected);
}

template<class Error, class Func>
void expect(Func run) {
    try {
        run();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error("expected fault or refusal was not observed");
}

template<class Func>
void fail_copy(std::size_t bytes, unsigned count, Func run) {
    g_fault_size = bytes;
    g_fault_remaining = count;
    expect<std::bad_alloc>(run);
    MDBXC_TEST_ASSERT(g_fault_remaining == 0);
}

mdbxc::Embedding embedding() {
    mdbxc::Embedding result;
    result.dim = 2;
    result.values = {1.0f, 0.0f};
    return result;
}

void exercise_vector() {
    const auto cfg = config_for("vector");
    Snapshot expected;
    {
        auto conn = mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(kOrigin, kDatabase);
        mdbxc::VectorStore store(conn, "docs");
        FaultSink sink(conn);
        mdbxc::sync::SyncCaptureScope scope(conn, sink);
        auto sample = embedding();
        const auto id = store.add(sample, "seed");
        expected = snapshot(conn);
        MDBXC_TEST_ASSERT(sink.m_record_count == 4);
        sample.dim++;
        expect<std::invalid_argument>([&store, &sample]() { store.add(sample, "bad"); });
        sample.dim--;
        const std::string text(1531, 'v');
        fail_copy(text.size(), 1, [&store, &sample, &text]() { store.add(sample, text); });
        MDBXC_TEST_ASSERT(sink.m_record_count == 6);
        for (bool flush : {false, true}) {
            sink.m_fail_flush = flush;
            sink.m_fail_record = flush ? 0 : sink.m_record_count + 4;
            expect<Failure>([&store, &sample]() { store.add(sample, "abort"); });
            sink.m_fail_record = flush ? 0 : sink.m_record_count + 3;
            expect<Failure>([&store, id]() { store.erase(id); });
            sink.m_fail_record = flush ? 0 : sink.m_record_count + 4;
            expect<Failure>([&store]() { store.clear(); });
            MDBXC_TEST_ASSERT(snapshot(conn) == expected);
            MDBXC_TEST_ASSERT(store.search(sample, 2).at(0).text == "seed");
        }
    }
    MDBXC_TEST_ASSERT(snapshot(mdbxc::Connection::create(cfg)) == expected);
}

void exercise_versioned() {
    const auto cfg = config_for("versioned");
    Snapshot expected;
    {
        auto conn = mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(kOrigin, kDatabase);
        mdbxc::KeyValueTable<int, std::string> table(conn, "versioned");
        FaultSink sink(conn);
        mdbxc::sync::VersionedKeyValueTable<int, std::string> versioned(table, sink);
        mdbxc::sync::SyncCaptureScope scope(conn, sink);
        versioned.insert_or_assign(1, "seed", {1});
        expected = snapshot(conn);
        const std::string value(1531, 'v');
        // First copy encodes before writing; second builds the revisioned op.
        for (unsigned ordinal : {1u, 2u}) {
            fail_copy(value.size(), ordinal, [&versioned, &value]() {
                versioned.insert_or_assign(1, value, {2});
            });
            MDBXC_TEST_ASSERT(snapshot(conn) == expected);
        }
        for (bool flush : {false, true}) {
            sink.m_fail_flush = flush;
            sink.m_fail_record = flush ? 0 : sink.m_record_count + 1;
            expect<Failure>([&versioned]() { versioned.insert_or_assign(1, "abort", {2}); });
            sink.m_fail_record = flush ? 0 : sink.m_record_count + 1;
            expect<Failure>([&versioned]() { versioned.erase(1, {2}); });
            MDBXC_TEST_ASSERT(snapshot(conn) == expected);
        }
    }
    MDBXC_TEST_ASSERT(snapshot(mdbxc::Connection::create(cfg)) == expected);
}

using KeyCodec = mdbxc::sync::KeyValueLogicalInt32Codec<int>;
using ValueCodec = mdbxc::sync::KeyValueLogicalStringCodec<std::string>;
using Multi = mdbxc::sync::KeyMultiValueTableLogicalAdapter<int, std::string, KeyCodec, ValueCodec>;
using Ordered = mdbxc::sync::KeyOrderedMultiValueTableLogicalAdapter<int, std::string, KeyCodec, ValueCodec>;
using Pair = mdbxc::sync::KeyValueTableLogicalAdapter<int, std::string, KeyCodec, ValueCodec>;
using Set = mdbxc::sync::KeyTableLogicalAdapter<int, KeyCodec>;
using Vector = mdbxc::sync::VectorStoreLogicalAdapter;
using Destructive = mdbxc::sync::KeyOrderedMultiValueTableDestructiveLogicalAdapter<
    int, std::string, KeyCodec, ValueCodec>;
using Engine = mdbxc::sync::SyncEngine;
using Change = mdbxc::sync::LogicalChange;

mdbxc::sync::LogicalSchemaRecord schema_for(const mdbxc::sync::ILogicalTableAdapter& adapter) {
    mdbxc::sync::LogicalSchemaRecord record;
    record.dbi_name = adapter.primary_dbi();
    record.dbi_names = adapter.affected_dbis();
    record.kind = adapter.schema_ref().kind;
    record.schema_version = adapter.schema_ref().schema_version;
    if (record.kind == mdbxc::sync::LogicalTableKind::KeyOrderedMultiValue) {
        record.ordered_delivery_origin_node_id = kOrigin;
    }
    return record;
}

// Throw only after the actual outbox has staged the frame and origin sequence.
class FailingOutbox : public mdbxc::sync::ILogicalDeliveryOutbox {
public:
    explicit FailingOutbox(Engine& engine) : m_engine(engine) {}

    mdbxc::sync::LogicalDeliveryEnvelope enqueue_logical_delivery(
            MDBX_txn* txn, const mdbxc::sync::DbId& destination,
            const mdbxc::sync::NodeId& receiver, const mdbxc::sync::LogicalChangeFrame& frame,
            const mdbxc::sync::CodecBounds* bounds) override {
        m_engine.enqueue_logical_delivery(txn, destination, receiver, frame, bounds);
        throw Failure();
    }

private:
    Engine& m_engine;
};

void stage(Pair::LogicalCaptureSession& session) { session.insert_or_assign(1, "hello"); }
void stage(Set::LogicalCaptureSession& session) { session.insert(1); }
void stage(Multi::LogicalCaptureSession& session) { session.insert(1, "hello"); }
void stage(Ordered::LogicalCaptureSession& session) { session.append(1, "hello"); }
void stage(Destructive::LogicalCaptureSession& session) { session.append(1, "hello"); }
void stage(Vector::LogicalCaptureSession& session) {
    auto invalid = embedding();
    ++invalid.dim;
    expect<std::invalid_argument>([&session, &invalid]() { session.add(invalid, "invalid"); });
    session.add(embedding(), "hello");
}

template<class Adapter>
void fail_output_copy(Adapter& adapter) {
    auto session = adapter.begin_capture_session();
    stage(*session);
    std::vector<Change> out;
    fail_copy(sizeof(Change), 1, [&session, &out]() { session->commit(out); });
    MDBXC_TEST_ASSERT(out.empty() && session->pending_size() == 0);
    expect<std::logic_error>([&session, &out]() { session->commit(out); });
}

// Destructive ordered v2 supports only commit_to_outbox().
void fail_output_copy(Destructive&) {}

enum class SessionFault { Rollback, Outbox, Flush, Copy };

void exercise_vector_rollback() {
    const auto cfg = config_for("vector_rollback");
    Snapshot before;
    {
        const auto conn = mdbxc::Connection::create(cfg);
        mdbxc::VectorStore store(conn, "items");
        Vector adapter(store);
        Engine engine(conn);
        engine.initialize_local_identity(kOrigin, kDatabase);
        engine.initialize_logical_adapter_schema(adapter, adapter.schema_record());
        store.add(embedding(), "seed");
        before = snapshot(conn);
        auto session = adapter.begin_capture_session();
        session->add(embedding(), "aborted");
        // Even a second allocation failure while rebuilding the RAM index
        // must not expose the rolled-back addition on the next search.
        g_fault_size = sizeof(std::pair<std::uint64_t, mdbxc::Embedding>);
        g_fault_remaining = 1;
        session->rollback();
        MDBXC_TEST_ASSERT(g_fault_remaining == 0);
        session.reset();
        MDBXC_TEST_ASSERT(snapshot(conn) == before);
        const auto hits = store.search(embedding(), 2);
        MDBXC_TEST_ASSERT(hits.size() == 1 && hits.front().text == "seed");
    }
    MDBXC_TEST_ASSERT(snapshot(mdbxc::Connection::create(cfg)) == before);
}

template<class Adapter, class Table = typename Adapter::table_type, class... Args>
void exercise_session(const char* name, Args... args) {
    const auto cfg = config_for(name);
    Snapshot expected;
    {
        auto conn = mdbxc::Connection::create(cfg);
        Engine engine(conn);
        engine.initialize_local_identity(kOrigin, kDatabase);
        Table table(conn, "items");
        Adapter adapter(table, "logical.items", args...);
        engine.initialize_logical_adapter_schema(adapter, schema_for(adapter));
        FaultSink sink(conn);
        mdbxc::sync::SyncCaptureScope scope(conn, sink);
        const Snapshot before = snapshot(conn);
        FailingOutbox failing(engine);
        for (auto fault : {SessionFault::Rollback, SessionFault::Outbox,
                           SessionFault::Flush, SessionFault::Copy}) {
            auto session = adapter.begin_capture_session();
            stage(*session);
            MDBXC_TEST_ASSERT(session->pending_size() == 1);
            const auto commit = [&session, &engine]() {
                session->commit_to_outbox(engine, kDestination, kReceiver);
            };
            switch (fault) {
            case SessionFault::Rollback:
                session->rollback();
                break;
            case SessionFault::Outbox:
                expect<Failure>([&session, &failing]() {
                    session->commit_to_outbox(failing, kDestination, kReceiver);
                });
                break;
            case SessionFault::Flush:
                sink.m_fail_flush = true;
                expect<Failure>(commit);
                sink.m_fail_flush = false;
                break;
            case SessionFault::Copy:
                fail_copy(sizeof(Change), 1, commit);
                break;
            }
            MDBXC_TEST_ASSERT(session->pending_size() == 0);
            expect<std::logic_error>(commit);
            session.reset();
            MDBXC_TEST_ASSERT(snapshot(conn) == before);
            MDBXC_TEST_ASSERT(sink.m_record_count == 0);
        }
        fail_output_copy(adapter);
        MDBXC_TEST_ASSERT(snapshot(conn) == before);
        auto next = adapter.begin_capture_session();
        stage(*next);
        const auto envelope = next->commit_to_outbox(engine, kDestination, kReceiver);
        next.reset();
        MDBXC_TEST_ASSERT(envelope.origin_sequence == 1 && sink.m_record_count == 0);
        expected = snapshot(conn);
        MDBXC_TEST_ASSERT(expected.at(adapter.primary_dbi()).size() == 1);
        MDBXC_TEST_ASSERT(expected.at("_mdbxc_changelog").empty());
    }
    const auto conn = mdbxc::Connection::create(cfg);
    MDBXC_TEST_ASSERT(snapshot(conn) == expected);
    Engine engine(conn);
    const auto pending = engine.pending_logical_deliveries(kDestination, kReceiver);
    MDBXC_TEST_ASSERT(pending.size() == 1 && pending.front().origin_sequence == 1);
    MDBXC_TEST_ASSERT(pending.front().frame.changes.size() == 1);
}

enum class LogicalFault { Duplicate, Suppressed, Discard, Codec, Flush, LateFlush, Unsupported };

// Model corruption introduced by a previous process. An invalid suffix after a
// matching duplicate fails decoding only AFTER the first physical deletion.
void corrupt(const Connection& conn, const std::string& name, bool duplicate) {
    auto txn = conn->transaction();
    MDBX_dbi dbi;
    const char* target = duplicate ? name.c_str() : "_mdbxc_logical_dbi_bindings";
    MDBXC_TEST_ASSERT(mdbx_dbi_open(txn.handle(), target, MDBX_DB_ACCEDE, &dbi) == MDBX_SUCCESS);
    mdbxc::SerializeScratch scratch;
    MDBX_val key = duplicate ? mdbxc::serialize_key<true>(1, scratch)
                             : mdbxc::serialize_key<true>(name, scratch);
    std::uint8_t marker = 0xff;
    MDBX_val malformed{&marker, 1};
    MDBXC_TEST_ASSERT(mdbx_put(txn.handle(), dbi, &key, &malformed, MDBX_UPSERT) == MDBX_SUCCESS);
    txn.commit();
}

void exercise_automatic(const char* name, LogicalFault fault) {
    const auto cfg = config_for(name);
    Snapshot expected;
    {
        auto conn = mdbxc::Connection::create(cfg);
        mdbxc::sync::SyncEngine engine(conn);
        engine.initialize_local_identity(kOrigin, kDatabase);
        Multi::table_type table(conn, "duplicates");
        Multi multi(table, "logical.multi.v3", 3);
        engine.bind_key_multi_value_logical_capture(multi, kDestination, schema_for(multi));
        Ordered::table_type log(conn, "ordered");
        Ordered ordered(log, "logical.ordered.v1");
        engine.bind_key_ordered_multi_value_logical_capture(ordered, kDestination, schema_for(ordered));
        mdbxc::KeyTable<int> keys(conn, "raw");
        table.insert(1, "seed");
        log.append(1, "seed");
        if (fault == LogicalFault::Duplicate || fault == LogicalFault::Suppressed) {
            corrupt(conn, table.dbi_name(), fault == LogicalFault::Duplicate);
        }
        FaultSink sink(conn);
        mdbxc::sync::SyncCaptureScope scope(conn, sink);
        expected = snapshot(conn);
        auto txn = conn->transaction();
        switch (fault) {
        case LogicalFault::Duplicate:
            expect<std::runtime_error>([&table, &txn]() { table.erase(1, "seed", txn); });
            MDBXC_TEST_ASSERT(table.count(1, txn) == 1);
            break;
        case LogicalFault::Suppressed: {
            mdbxc::Connection::SyncCaptureSuppressionScope suppress(*conn, txn.handle());
            expect<std::runtime_error>([&table, &txn]() { table.insert(2, "forbidden", txn); });
            MDBXC_TEST_ASSERT(table.contains(2, txn));
            break;
        }
        case LogicalFault::Discard:
            table.insert(8, "discarded", txn);
            log.append(8, "discarded", txn);
            // Rollback must not need heap memory to notify registered captures.
            g_fault_size = 2 * sizeof(std::shared_ptr<mdbxc::sync::ILogicalDbiCapture>);
            g_fault_remaining = 1;
            txn.rollback();
            MDBXC_TEST_ASSERT(g_fault_remaining == 1);
            g_fault_remaining = 0;
            {
                auto next = conn->transaction();
                next.commit();
            }
            break;
        case LogicalFault::Codec: {
            const std::string value(1531, 'v');
            fail_copy(value.size(), 1, [&table, &value, &txn]() { table.insert(5, value, txn); });
            MDBXC_TEST_ASSERT(table.contains(5, txn));
            break;
        }
        case LogicalFault::Flush:
            keys.insert(3, txn);
            table.insert(3, "new", txn);
            log.append(3, "new", txn);
            sink.m_fail_flush = true;
            expect<Failure>([&txn]() { txn.commit(); });
            sink.m_fail_flush = false;
            break;
        case LogicalFault::LateFlush: {
            keys.insert(3, txn);
            table.insert(3, "new", txn);
            log.append(3, "new", txn);
            // Refuse the last logical flush after both raw and duplicate
            // capture have staged their records in this very transaction.
            MDBX_dbi dbi;
            MDBXC_TEST_ASSERT(mdbx_dbi_open(txn.handle(), "_mdbxc_sync_schema",
                                            MDBX_DB_ACCEDE, &dbi) == MDBX_SUCCESS);
            std::string id = ordered.schema_ref().schema_id;
            MDBX_val key{&id[0], id.size()};
            MDBXC_TEST_ASSERT(mdbx_del(txn.handle(), dbi, &key, nullptr) == MDBX_SUCCESS);
            expect<std::logic_error>([&txn]() { txn.commit(); });
            const auto staged = snapshot(txn.handle());
            MDBXC_TEST_ASSERT(staged.at("_mdbxc_changelog").size() == 1);
            MDBXC_TEST_ASSERT(staged.at("_mdbxc_logical_journal").size() >
                              expected.at("_mdbxc_logical_journal").size());
            break;
        }
        case LogicalFault::Unsupported:
            expect<std::logic_error>([&table, &txn]() { table.erase_range(1, 1, txn); });
            expect<std::logic_error>([&log, &txn]() { log.clear(txn); });
            txn.commit();
            break;
        }
        if (fault != LogicalFault::Discard && fault != LogicalFault::Unsupported) {
            require_rejected(txn);
            require_rejected(txn);
            txn.rollback();
        }
        MDBXC_TEST_ASSERT(snapshot(conn) == expected);
        MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(kDestination) == 2);
    }
    MDBXC_TEST_ASSERT(snapshot(mdbxc::Connection::create(cfg)) == expected);
}

template<class Check>
bool run(const char* name, Check check) {
    try {
        check();
        std::printf("PASS %s\n", name);
        return true;
    } catch (const std::exception& e) {
        g_fault_remaining = 0;
        std::fprintf(stderr, "FAIL %s: %s\n", name, e.what());
        return false;
    }
}

} // namespace

int main() {
    using Test = std::pair<const char*, Family>;
    const Test tests[] = {
        {"map", Family::Map}, {"keys", Family::Keys}, {"value", Family::Value},
        {"sequence", Family::Sequence}, {"metadata", Family::Metadata}
    };
    bool is_pass = true;
    for (const auto& test : tests) {
        is_pass &= run(test.first, [&test]() { exercise_raw(test.first, test.second); });
    }
    is_pass &= run("vector", exercise_vector);
    is_pass &= run("versioned", exercise_versioned);
    is_pass &= run("typed_map", []() { exercise_session<Pair>("typed_map"); });
    is_pass &= run("typed_set", []() { exercise_session<Set>("typed_set"); });
    is_pass &= run("typed_multi", []() { exercise_session<Multi>("typed_multi"); });
    is_pass &= run("typed_ordered", []() { exercise_session<Ordered>("typed_ordered"); });
    is_pass &= run("typed_destructive", []() {
        exercise_session<Destructive>("typed_destructive", "elements", "by_key");
    });
    is_pass &= run("typed_vector", []() { exercise_session<Vector, mdbxc::VectorStore>("typed_vector"); });
    is_pass &= run("vector_rollback", exercise_vector_rollback);
    using LogicalTest = std::pair<const char*, LogicalFault>;
    const LogicalTest automatic[] = {
        {"duplicate", LogicalFault::Duplicate}, {"suppressed", LogicalFault::Suppressed},
        {"discard", LogicalFault::Discard}, {"codec", LogicalFault::Codec},
        {"flush", LogicalFault::Flush}, {"late_flush", LogicalFault::LateFlush},
        {"unsupported", LogicalFault::Unsupported}
    };
    for (const auto& test : automatic) {
        is_pass &= run(test.first, [&test]() { exercise_automatic(test.first, test.second); });
    }
    return is_pass ? 0 : 1;
}
