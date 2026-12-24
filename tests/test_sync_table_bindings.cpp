#include "test_assert.hpp"
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/TableSequence.hpp>
using ByteKV = mdbxc::KeyValueTable<std::string, std::string>;
using UIntKV = mdbxc::KeyValueTable<std::uint64_t, std::string>;
#include <mdbx_containers/sync.hpp>

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace mdbxc;
using ConnectionPtr = std::shared_ptr<Connection>;
enum class Order { Bytewise, UInt64 }; // test data selector only
template<class Fn>
void refused(int code, Fn fn) {
    try { fn(); }
    catch (const MdbxException& error) {
        MDBXC_TEST_ASSERT(error.error_code() == code);
        return;
    }
    MDBXC_TEST_ASSERT(false);
}
using Op = sync::ChangeOpType;

sync::NodeId node(unsigned char id) {
    sync::NodeId value{};
    value[0] = id;
    return value;
}

const auto origin = node(1);
const auto receiver = node(2);
const auto replica = node(3);
const auto database = node(4);

ConnectionPtr connect_tracked(const std::string& path, bool tracked = true) {
    Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 32;
    cfg.track_table_bindings = tracked;
    return Connection::create(cfg);
}

sync::ChangeOp operation(const std::string& name, Op type, Order order, std::uint64_t key = 0) {
    sync::ChangeOp op;
    op.dbi_name = name;
    op.dbi_flags = order == Order::UInt64 ? MDBX_INTEGERKEY : MDBX_DB_DEFAULTS;
    op.op_type = type;
    if (type != Op::ClearTable) {
        if (order == Order::UInt64) {
            op.storage_key.resize(sizeof(key));
            std::memcpy(op.storage_key.data(), &key, sizeof(key));
        } else {
            op.storage_key.push_back('k');
        }
    }
    if (type == Op::Put) op.value.push_back('v');
    return op;
}

sync::ChangeBatch batch(std::uint64_t seq, std::initializer_list<sync::ChangeOp> ops) {
    sync::ChangeBatch result;
    result.origin_node_id = origin;
    result.seq = seq;
    result.ops = ops;
    return result;
}

void push(sync::SyncEngine& engine, const sync::ChangeBatch& changes) {
    sync::PushRequest request;
    request.sender = origin;
    request.db_id = database;
    request.batches.push_back(changes);
    const auto response = engine.handle_push(request);
    MDBXC_TEST_ASSERT(response.ok);
    MDBXC_TEST_ASSERT(engine.applied_cursor().last_seq_for(origin) == changes.seq);
}

void expect_open(const ConnectionPtr& conn, const std::string& name, Order order,
                 const Transaction& txn, std::uint64_t count) {
    const auto info = order == Order::UInt64 ? conn->inspect_table_for<std::uint64_t>(name, txn) :
        conn->inspect_table_for<std::string>(name, txn);
    MDBXC_TEST_ASSERT(info.status == TableStatus::FlagsMatch && info.entries == count);
    const auto actual = order == Order::UInt64 ? UIntKV::open_existing(conn, name, txn).count(txn) :
        ByteKV::open_existing(conn, name, txn).count(txn);
    MDBXC_TEST_ASSERT(actual == count);
}

void remote_creation(Order order) {
    const auto conn = connect_tracked(order == Order::UInt64 ? "integer.mdbx" : "bytewise.mdbx");
    sync::SyncEngine engine(conn);
    engine.initialize_local_identity(receiver, database);
    push(engine, batch(1, {operation("items", Op::Put, order, 7)}));
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    expect_open(conn, "items", order, read, 1);
    read.commit();
    if (order == Order::UInt64) {
        KeyValueTable<std::uint64_t, std::string> rows(conn, "items");
        MDBXC_TEST_ASSERT(rows.at(7) == "v");
    } else {
        KeyValueTable<std::string, std::string> rows(conn, "items");
        MDBXC_TEST_ASSERT(rows.at("k") == "v");
    }
}

void first_open_after_reconnect() {
    const std::string path = "preflight.mdbx";
    {
        const auto conn = connect_tracked(path);
        KeyValueTable<std::uint64_t, std::string> rows(conn, "items");
        MDBXC_TEST_ASSERT(rows.insert(7, "old"));
    }
    const auto conn = connect_tracked(path);
    sync::SyncEngine engine(conn);
    engine.initialize_local_identity(receiver, database);
    push(engine, batch(1, {operation("items", Op::Put, Order::UInt64, 256)}));
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    expect_open(conn, "items", Order::UInt64, read, 2);
}

std::uint64_t modification(const ConnectionPtr& conn, const Transaction& read) {
    const auto value = conn->inspect_table_for<std::uint64_t>("items", read).last_modification;
    MDBX_dbi dbi;
    check_mdbx(mdbx_dbi_open(read.handle(), "items", MDBX_DB_ACCEDE, &dbi), "verify DBI");
    MDBX_stat stat{};
    check_mdbx(mdbx_dbi_stat(read.handle(), dbi, &stat, sizeof(stat)), "verify local state");
    MDBXC_TEST_ASSERT(value != 0 && value == stat.ms_mod_txnid);
    check_mdbx(mdbx_dbi_open(read.handle(), nullptr, MDBX_DB_DEFAULTS, &dbi), "verify catalog");
    check_mdbx(mdbx_dbi_stat(read.handle(), dbi, &stat, sizeof(stat)), "verify catalog state");
    MDBXC_TEST_ASSERT(conn->inspect_environment(read).catalog_last_modification == stat.ms_mod_txnid);
    return value;
}

void replay(bool legacy) {
    const std::string path = legacy ? "legacy.mdbx" : "modern.mdbx";
    const auto changes = batch(1, {operation("items", Op::Delete, Order::UInt64, 1),
                                   operation("items", Op::Put, Order::UInt64, 3),
                                   operation("items", Op::ClearTable, Order::UInt64),
                                   operation("items", Op::Put, Order::UInt64, 256),
                                   operation("items", Op::Put, Order::UInt64, 7)});
    auto incoming = changes;
    if (legacy) {
        for (auto& op : incoming.ops) op.dbi_flags = 0;
    }
    std::uint64_t committed;
    {
        const auto conn = connect_tracked(path);
        sync::SyncEngine engine(conn);
        engine.initialize_local_identity(receiver, database);
        KeyValueTable<std::uint64_t, std::string> rows(conn, "items");
        MDBXC_TEST_ASSERT(rows.insert(1, "old"));
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        expect_open(conn, "items", Order::UInt64, read, 1);
        const auto before = modification(conn, read);
        read.commit();
        push(engine, incoming);
        read.begin();
        expect_open(conn, "items", Order::UInt64, read, 2);
        committed = modification(conn, read);
        MDBXC_TEST_ASSERT(committed != before);
        MDBXC_TEST_ASSERT(rows.at(256, read) == "v" && rows.at(7, read) == "v");
        read.commit();
        auto writer = conn->transaction();
        const auto repeated = engine.apply_batch_ex(writer.handle(), incoming);
        MDBXC_TEST_ASSERT(repeated.result == sync::ApplyResult::Skipped && repeated.last_applied_seq == 1);
        writer.commit();
        read.begin();
        MDBXC_TEST_ASSERT(modification(conn, read) == committed);
        MDBXC_TEST_ASSERT(engine.applied_cursor(read.handle()).last_seq_for(origin) == 1);
    }
    const auto conn = connect_tracked(path);
    sync::SyncEngine engine(conn);
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    expect_open(conn, "items", Order::UInt64, read, 2);
    MDBXC_TEST_ASSERT(modification(conn, read) == committed);
    MDBXC_TEST_ASSERT(engine.applied_cursor(read.handle()).last_seq_for(origin) == 1);
    auto rows = UIntKV::open_existing(conn, "items", read);
    std::vector<std::uint64_t> seen;
    const auto visit = [&seen](MappedBytes key, MappedBytes) {
        std::uint64_t decoded = 0;
        MDBXC_TEST_ASSERT(key.size == sizeof(decoded));
        std::memcpy(&decoded, key.data, key.size);
        seen.push_back(decoded);
        return true;
    };
    ReadBudget budget(ReadLimits{});
    MDBXC_TEST_ASSERT(rows.for_each_range_view(0, UINT64_MAX, budget, visit, read) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(seen.size() == 2 && seen[0] == 7 && seen[1] == 256);
}

void rollback_and_retry() {
    const auto conn = connect_tracked("rollback.mdbx");
    sync::SyncEngine engine(conn);
    engine.initialize_local_identity(receiver, database);
    const auto first = batch(1, {operation("items", Op::Put, Order::Bytewise)});
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        {
            auto write = conn->transaction();
            MDBXC_TEST_ASSERT(engine.apply_batch(write.handle(), first) == sync::ApplyResult::Applied);
            auto moved = std::move(write);
            MDBXC_TEST_ASSERT(conn->inspect_table("items", moved).entries == 1);
            MDBXC_TEST_ASSERT(engine.apply_batch(moved.handle(), first) == sync::ApplyResult::Skipped);
            if (attempt == 0) moved.rollback();
            if (attempt == 1) {
                moved.mark_uncommittable();
                bool rejected = false;
                try { moved.commit(); } catch (const MdbxException&) { rejected = true; }
                MDBXC_TEST_ASSERT(rejected);
            }
            // Third attempt discards the writer on scope exit.
        }
        MDBXC_TEST_ASSERT(engine.applied_cursor().last_seq_for(origin) == 0);
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        refused(MDBX_NOTFOUND, [&conn, &read] { ByteKV::open_existing(conn, "items", read); });
    }
    // Reuse the name for a different order. No aborted binding may survive.
    const auto retry = batch(1, {operation("items", Op::Put, Order::UInt64, 7)});
    conn->begin();
    MDBXC_TEST_ASSERT(engine.apply_batch(conn->current_txn()->handle(), retry) == sync::ApplyResult::Applied);
    conn->commit();
    MDBXC_TEST_ASSERT(engine.applied_cursor().last_seq_for(origin) == 1);
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    expect_open(conn, "items", Order::UInt64, read, 1);
}

void selective_replay() {
    const auto src = connect_tracked("selective-source.mdbx");
    sync::SyncEngine source(src);
    source.initialize_local_identity(origin, database);
    KeyValueTable<std::uint64_t, std::string> typed(src, "items");
    sync::SelectiveReplicationDescriptor descriptor;
    descriptor.scope_id = "subset";
    descriptor.designated_writer_origin = origin;
    descriptor.manifest.push_back(sync::SelectiveReplicationDbi::from(typed));
    source.register_selective_replication_scope(descriptor);
    {
        sync::ThreadLocalChangeAccumulator sink(src);
        sync::SyncCaptureScope capture(src, sink);
        auto read = src->transaction(TransactionMode::READ_ONLY);
        auto rows = UIntKV::open_existing(src, "items", read);
        read.commit();
        auto write = src->transaction();
        MDBXC_TEST_ASSERT(typed.insert(7, "a", write));
        MDBXC_TEST_ASSERT(rows.insert(256, "b", write));
        write.commit();
    }
    sync::ScopedPullRequest pull;
    pull.requester = receiver;
    pull.db_id = database;
    pull.scope_id = descriptor.scope_id;
    const auto page = source.handle_scoped_pull(pull);
    MDBXC_TEST_ASSERT(page.ok && page.batches.size() == 1 && page.batches[0].ops.size() == 2);
    const auto dst = connect_tracked("selective-target.mdbx");
    sync::SyncEngine target(dst);
    target.initialize_local_identity(receiver, database);
    sync::ScopedPushRequest request;
    request.sender = origin;
    request.db_id = database;
    request.descriptor = page.descriptor;
    request.batches = page.batches;
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        const auto applied = target.handle_scoped_push(request);
        MDBXC_TEST_ASSERT(applied.ok && applied.receiver_sequence == 1);
        MDBXC_TEST_ASSERT(target.applied_cursor().last_seq_by_origin.empty());
        auto read = dst->transaction(TransactionMode::READ_ONLY);
        expect_open(dst, "items", Order::UInt64, read, 2);
    }
    KeyValueTable<std::uint64_t, std::string> copy(dst, "items");
    MDBXC_TEST_ASSERT(copy.at(7) == "a" && copy.at(256) == "b");
}

void atomic_push_conflict() {
    const auto conn = connect_tracked("conflict.mdbx");
    sync::SyncEngine engine(conn);
    engine.initialize_local_identity(receiver, database);
    KeyValueTable<std::string, std::string> existing(conn, "existing");
    MDBXC_TEST_ASSERT(existing.insert("k", "old"));
    sync::PushRequest request;
    request.sender = origin;
    request.db_id = database;
    request.batches.push_back(batch(1, {operation("items", Op::Put, Order::Bytewise),
                                        operation("existing", Op::ClearTable, Order::Bytewise)}));
    request.batches.push_back(batch(2, {operation("existing", Op::Put, Order::UInt64, 7)}));
    const auto rejected = engine.handle_push(request);
    MDBXC_TEST_ASSERT(!rejected.ok && rejected.error_code == sync::SyncResponseErrorCode::ApplyConflict);
    MDBXC_TEST_ASSERT(engine.applied_cursor().last_seq_for(origin) == 0);
    MDBXC_TEST_ASSERT(existing.at("k") == "old");
    {
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        expect_open(conn, "existing", Order::Bytewise, read, 1);
        MDBXC_TEST_ASSERT(conn->inspect_table("items", read).status == TableStatus::Missing);
    }
    // Same name, same flags and potentially the very same DBI slot. A stale
    // record from the rejected first batch must not certify this native open.
    auto write = conn->transaction();
    MDBX_dbi dbi;
    check_mdbx(mdbx_dbi_open(write.handle(), "items", MDBX_CREATE, &dbi), "native open after rollback");
    write.commit();
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    refused(MDBX_INCOMPATIBLE, [&conn, &read] { ByteKV::open_existing(conn, "items", read); });
}

void unmanaged_creation(bool tracked) {
    const auto conn = connect_tracked(tracked ? "native.mdbx" : "disabled.mdbx", tracked);
    sync::SyncEngine engine(conn);
    engine.initialize_local_identity(receiver, database);
    const auto first = batch(1, {operation("items", Op::Put, Order::Bytewise)});
    if (tracked) {
        MDBX_txn* native = nullptr;
        check_mdbx(mdbx_txn_begin(conn->env_handle(), nullptr, MDBX_TXN_READWRITE, &native), "native begin");
        try {
            MDBXC_TEST_ASSERT(engine.apply_batch(native, first) == sync::ApplyResult::Applied);
        } catch (...) {
            mdbx_txn_abort(native);
            throw;
        }
        check_mdbx(mdbx_txn_commit(native), "native commit");
    } else {
        push(engine, first);
    }
    push(engine, batch(2, {operation("items", Op::Put, Order::Bytewise)}));
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    refused(MDBX_INCOMPATIBLE, [&conn, &read] { ByteKV::open_existing(conn, "items", read); });
}

sync::PullResponse snapshot_page(sync::SyncEngine& source, sync::PullRequest& request) {
    const auto response = source.handle_pull(request);
    MDBXC_TEST_ASSERT(response.ok && response.is_full_snapshot);
    request.full_snapshot_id = response.snapshot_chunk.snapshot_id;
    request.full_snapshot_continuation = response.snapshot_chunk.continuation;
    return response;
}

void atomic_setup_replication() {
    const auto src = connect_tracked("setup-source.mdbx", false);
    sync::FullSnapshotExportOptions options;
    options.replacement_scope = sync::FullSnapshotScope::CompleteUserDatabase;
    sync::SyncEngine source(src, sync::ConflictPolicy::Reject, options);
    source.initialize_local_identity(origin, database);
    {
        sync::ThreadLocalChangeAccumulator sink(src);
        sync::SyncCaptureScope capture(src, sink);
        auto write = src->transaction();
        ByteKV::create_only(src, "records", write, {{"key", "discarded"}});
        write.rollback();
        write.begin();
        UIntKV::create_only(src, "index", write);
        ByteKV::create_only(src, "records", write, {{"key", "first"}});
        ByteKV::create_only(src, "schema", write, {{"version", "v1"}});
        write.commit();

        auto read = src->transaction(TransactionMode::READ_ONLY);
        auto records = ByteKV::open_existing(src, "records", read);
        expect_open(src, "index", Order::UInt64, read, 0);
        read.commit();
        // Neither the DBI-local sequence nor a create-only transaction emits a batch.
        TableSequence ids(records);
        write.begin();
        MDBXC_TEST_ASSERT(ids.next(write) == 1);
        write.commit();
        write.begin();
        ByteKV::create_only(src, "empty", write);
        write.commit();
        read.begin();
        MDBXC_TEST_ASSERT(ids.current(read) == 1);
        expect_open(src, "empty", Order::Bytewise, read, 0);
    }

    sync::PullRequest request;
    request.requester = receiver;
    request.db_id = database;
    const auto page = source.handle_pull(request);
    MDBXC_TEST_ASSERT(page.ok && !page.has_more && page.batches.size() == 1);
    const auto& changes = page.batches.front();
    MDBXC_TEST_ASSERT(changes.origin_node_id == origin && changes.seq == 1 && changes.ops.size() == 2);
    for (const auto& op : changes.ops) MDBXC_TEST_ASSERT(op.op_type == Op::Put);

    for (bool full : {false, true}) {
        const auto dst = connect_tracked(full ? "setup-full.mdbx" : "setup-delta.mdbx");
        sync::SyncEngine target(dst);
        target.initialize_local_identity(full ? replica : receiver, database);
        if (full) {
            request.requester = replica;
            request.request_full_snapshot = true;
            const auto snapshot = snapshot_page(source, request);
            MDBXC_TEST_ASSERT(!snapshot.has_more);
            MDBXC_TEST_ASSERT(target.apply_full_snapshot_chunk(snapshot.snapshot_chunk).completed);
        } else {
            push(target, changes);
        }
        auto read = dst->transaction(TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(target.applied_cursor(read.handle()).last_seq_for(origin) == 1);
        auto records = ByteKV::open_existing(dst, "records", read);
        MDBXC_TEST_ASSERT(records.at("key", read) == "first");
        MDBXC_TEST_ASSERT(ByteKV::open_existing(dst, "schema", read).at("version", read) == "v1");
        MDBXC_TEST_ASSERT(TableSequence(records).current(read) == 0);
        if (full) {
            expect_open(dst, "index", Order::UInt64, read, 0);
            expect_open(dst, "empty", Order::Bytewise, read, 0);
        } else {
            MDBXC_TEST_ASSERT(dst->inspect_table_for<std::uint64_t>("index", read).status == TableStatus::Missing);
            MDBXC_TEST_ASSERT(dst->inspect_table("empty", read).status == TableStatus::Missing);
        }
    }
}

void snapshot(bool check_source) {
    const std::string path = check_source ? "export.mdbx" : "source.mdbx";
    {
        const auto conn = connect_tracked(path);
        sync::SyncEngine engine(conn);
        engine.initialize_local_identity(receiver, database);
        push(engine, batch(1, {operation("items", Op::Put, Order::UInt64, 256),
                               operation("words", Op::Put, Order::Bytewise)}));
    }
    const auto conn = connect_tracked(path);
    sync::FullSnapshotExportOptions options;
    options.replacement_scope = sync::FullSnapshotScope::CompleteUserDatabase;
    sync::SyncEngine source(conn, sync::ConflictPolicy::Reject, options);
    sync::PullRequest request;
    request.requester = replica;
    request.db_id = database;
    request.request_full_snapshot = true;
    request.max_bytes = 1;
    request.max_single_batch_bytes = 8192;
    auto page = snapshot_page(source, request);
    MDBXC_TEST_ASSERT(page.has_more);
    if (check_source) {
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        expect_open(conn, "items", Order::UInt64, read, 1);
        expect_open(conn, "words", Order::Bytewise, read, 1);
        return;
    }
    const auto dst = connect_tracked("replica.mdbx");
    sync::SyncEngine target(dst);
    target.initialize_local_identity(replica, database);
    while (page.has_more) {
        MDBXC_TEST_ASSERT(!target.apply_full_snapshot_chunk(page.snapshot_chunk).completed);
        MDBXC_TEST_ASSERT(target.applied_cursor().last_seq_for(origin) == 0);
        auto read = dst->transaction(TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(dst->inspect_table("items", read).status == TableStatus::Missing);
        read.commit();
        page = snapshot_page(source, request);
    }
    MDBXC_TEST_ASSERT(target.apply_full_snapshot_chunk(page.snapshot_chunk).completed);
    MDBXC_TEST_ASSERT(target.applied_cursor().last_seq_for(origin) == 1);
    auto read = dst->transaction(TransactionMode::READ_ONLY);
    expect_open(dst, "items", Order::UInt64, read, 1);
    expect_open(dst, "words", Order::Bytewise, read, 1);
}

void ordinary_noops() {
    const auto conn = connect_tracked("noop.mdbx");
    sync::SyncEngine peer(conn, sync::ConflictPolicy::LastWriterWins);
    peer.initialize_local_identity(receiver, database);
    sync::ThreadLocalChangeAccumulator sink(conn);
    UIntKV base(conn, "items");
    sync::VersionedKeyValueTable<std::uint64_t, std::string> registered(base, sink);
    auto put = operation("items", Op::Put, Order::UInt64, 7);
    put.op_flags = sync::OP_HAS_REVISION_KEY;
    put.revision_key = {1, 10};
    push(peer, batch(1, {put}));
    auto write = conn->transaction();
    MDBXC_TEST_ASSERT(!base.erase(8, write));
    MDBXC_TEST_ASSERT(!base.insert(7, "duplicate", write));
    write.commit();
    MDBXC_TEST_ASSERT(base.at(7) == "v" && base.count() == 1);
    MDBXC_TEST_ASSERT(peer.applied_cursor().last_seq_for(origin) == 1);
}

} // namespace

int main() {
    struct Scenario {
        const char* name;
        void (*run)();
    };
    const Scenario scenarios[] = {
        {"versioned ordinary no-ops", ordinary_noops},
        {"push bytewise", []() { remote_creation(Order::Bytewise); }},
        {"push UInt64", []() { remote_creation(Order::UInt64); }},
        {"preflight after reopen", first_open_after_reconnect},
        {"tracked Delete/Put/Clear/Put", []() { replay(false); }},
        {"legacy zero flags", []() { replay(true); }},
        {"rollback and reuse", rollback_and_retry},
        {"atomic push conflict", atomic_push_conflict},
        {"selective capture and replay", selective_replay},
        {"unmanaged writer", []() { unmanaged_creation(true); }},
        {"tracking disabled", []() { unmanaged_creation(false); }},
        {"atomic setup: incremental vs complete", atomic_setup_replication},
        {"snapshot export", []() { snapshot(true); }},
        {"snapshot import", []() { snapshot(false); }}
    };
    int failures = 0;
    for (const auto& test : scenarios) {
        try {
            test.run();
            std::cout << "PASS " << test.name << std::endl;
        } catch (const std::exception& e) {
            std::cerr << "FAIL " << test.name << ": " << e.what() << std::endl;
            ++failures;
        }
    }
    return failures ? 1 : 0;
}
