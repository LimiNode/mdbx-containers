#include "test_assert.hpp"
#include <mdbx_containers/tables.hpp>
#if MDBXC_SYNC_ENABLED
#include <mdbx_containers/sync.hpp>
#endif

namespace {
using Map = mdbxc::KeyValueTable<std::string, std::string>;
using Rows = std::vector<std::pair<std::string, std::string>>;
using Conn = std::shared_ptr<mdbxc::Connection>;

int initial(const MDBX_val* left, const MDBX_val* right) noexcept {
    if (!left->iov_len || !right->iov_len)
        return (left->iov_len != 0) - (right->iov_len != 0);
    return *static_cast<const unsigned char*>(left->iov_base) -
           *static_cast<const unsigned char*>(right->iov_base);
}

Conn open(const std::string& path, bool tracked, bool read_only = false, bool dupsort = false) {
    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.track_table_bindings = tracked;
    cfg.max_dbs = 64;
    cfg.read_only = read_only;
    auto conn = mdbxc::Connection::create(cfg);
    auto txn = conn->transaction(read_only ? mdbxc::TransactionMode::READ_ONLY : mdbxc::TransactionMode::WRITABLE);
    MDBX_dbi dbi;
#   ifdef _MSC_VER
#       pragma warning(push)
#       pragma warning(disable: 4996)
#   elif defined(__GNUC__)
#       pragma GCC diagnostic push
#       pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#   endif
    auto flags = read_only ? MDBX_DB_DEFAULTS : MDBX_CREATE;
    if (dupsort) flags |= MDBX_DUPSORT;
    mdbxc::check_mdbx(mdbx_dbi_open_ex(txn.handle(), "rows", flags,
                                        &dbi, initial, nullptr), "Test custom key order");
#   ifdef _MSC_VER
#       pragma warning(pop)
#   elif defined(__GNUC__)
#       pragma GCC diagnostic pop
#   endif
    txn.commit();
    return conn;
}

void expect(Map& map, const std::string& key, const std::string& value) {
    const auto rows = map.retrieve_all();
    MDBXC_TEST_ASSERT(rows.size() == 1 && rows.begin()->first == key && rows.begin()->second == value);
}

// All stored keys start with 'l'. The comparator makes "lz" and "la"
// equivalent despite their byte order. Exercise each lookup as the first
// access to its DBI, with both a borrowed handle and a managed transaction.
template<class Table>
void range_metadata(const Table& table, std::size_t rows) {
    for (auto mode : {mdbxc::TransactionMode::READ_ONLY, mdbxc::TransactionMode::WRITABLE}) {
        {
            auto txn = table.connection()->transaction(mode);
            MDBXC_TEST_ASSERT(table.contains_range("lz", "la", txn));
            MDBXC_TEST_ASSERT(!table.contains_range("m", "a", txn.handle()));
            MDBXC_TEST_ASSERT(!table.contains_range("a", "k", txn));
            MDBXC_TEST_ASSERT(!table.contains_range("m", "z", txn));
            txn.rollback();
        }
        {
            auto txn = table.connection()->transaction(mode);
            MDBXC_TEST_ASSERT(table.count_range("lz", "la", txn.handle()) == rows);
            MDBXC_TEST_ASSERT(table.count_range("a", "l", txn) == rows);
            MDBXC_TEST_ASSERT(table.count_range("m", "a", txn) == 0);
            MDBXC_TEST_ASSERT(table.count_range("a", "k", txn) == 0);
            MDBXC_TEST_ASSERT(table.count_range("m", "z", txn) == 0);
            txn.rollback();
        }
    }
}

void local(const std::string& path, bool tracked) {
    const auto conn = open(path, tracked);
    Map map(conn, "rows", MDBX_DB_DEFAULTS);
    const std::string original("long-key\0with-binary-data", 25);
    MDBXC_TEST_ASSERT(map.insert(original, "old"));
    range_metadata(map, 1);
    MDBXC_TEST_ASSERT(!map.insert("l", "dup"));
    map.insert_or_assign("l", "new");
    expect(map, original, "new");
    map.append(Rows{{"left", "one"}, {"l", "two"}});
    expect(map, original, "two");
    map.append(std::map<std::string, std::string>{{"little", "different length"}});
    expect(map, original, "different length");
    auto writer = conn->transaction();
    const unsigned char k[] = {'l'}, v[] = {'b'};
    MDBXC_TEST_ASSERT(!map.insert_bytes({k, 1}, {v, 1}, writer));
    MDBXC_TEST_ASSERT(map.store_bytes({k, 1}, {v, 1}, writer));
    MDBXC_TEST_ASSERT(map.update("l", [&map, &writer](std::string& value) {
        MDBXC_TEST_ASSERT(value == "b");
        MDBXC_TEST_ASSERT(map.erase("left", writer));
        map.insert_or_assign("later", "two", writer);
        value = "end";
    }, writer));
    writer.commit();
    expect(map, "later", "end");
    auto rollback = conn->transaction();
    map.reconcile(Rows{{"l", "one"}}, rollback);
    rollback.rollback();
    expect(map, "later", "end");
    MDBXC_TEST_ASSERT(map.erase("l") && !map.erase("limit"));
    map.reconcile(Rows{{"limit", "one"}, {"l", "two"}});
    expect(map, "limit", "two");
}

void families(const std::string& path, bool tracked) {
    mdbxc::KeyTable<std::string> keys(open(path + "-keys", tracked), "rows");
    MDBXC_TEST_ASSERT(keys.insert("long"));
    range_metadata(keys, 1);
    mdbxc::AnyValueTable<std::string> any(open(path + "-any", tracked), "rows");
    any.set("long", 1);
    any.set("l", 2);
    MDBXC_TEST_ASSERT(any.keys() == std::vector<std::string>{"long"});
    mdbxc::MetadataTable meta(open(path + "-meta", tracked), "rows");
    meta.set_string("long", "a");
    meta.set_string("l", "b");
    MDBXC_TEST_ASSERT(meta.get_string("long") == "b" && meta.erase("l"));
    mdbxc::KeyMultiValueTable<std::string, std::string> multi(open(path + "-multi", tracked, false, true), "rows");
    multi.insert("long", "a");
    multi.insert("l", "b");
    MDBXC_TEST_ASSERT(multi.count("long") == 2);
    range_metadata(multi, 2);
    mdbxc::KeyOrderedMultiValueTable<std::string, std::string> ordered(
        open(path + "-ordered", tracked, false, true), "rows");
    ordered.append("long", "a");
    ordered.append("l", "b");
    MDBXC_TEST_ASSERT(ordered.count("long") == 2);
}

#if MDBXC_SYNC_ENABLED
namespace sync = mdbxc::sync;

void versioned(const std::string& path, bool tracked) {
    const auto conn = open(path + "-versioned", tracked);
    sync::SyncEngine engine(conn);
    engine.initialize_local_identity(sync::NodeId{{1}}, sync::DbId{{3}});
    Map rows(conn, "rows");
    sync::ThreadLocalChangeAccumulator sink(conn);
    sync::SyncCaptureScope guard(conn, sink);
    sync::VersionedKeyValueTable<std::string, std::string> table(rows, sink);
    table.insert_or_assign("long", "a", {1});
    for (bool erase : {false, true}) {
        bool rejected = false;
        try {
            if (erase) table.erase("l", {2});
            else table.insert_or_assign("l", "b", {2});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        MDBXC_TEST_ASSERT(rejected);
        expect(rows, "long", "a");
    }
    table.insert_or_assign("long", "b", {2});
    expect(rows, "long", "b");
}

void scoped_and_snapshot(const std::string& path, bool tracked) {
    const sync::NodeId writer = {{1}}, replica = {{2}};
    const sync::DbId db = {{3}};
    auto src = open(path + "-select-source", tracked);
    auto dst = open(path + "-select-target", tracked);
    sync::SyncEngine a(src), b(dst);
    a.initialize_local_identity(writer, db);
    b.initialize_local_identity(replica, db);
    Map rows(src, "rows"), copy(dst, "rows");
    sync::SelectiveReplicationDescriptor scope;
    scope.scope_id = "only-rows";
    scope.designated_writer_origin = writer;
    scope.manifest.push_back(sync::SelectiveReplicationDbi::from(rows));
    a.register_selective_replication_scope(scope);
    b.register_selective_replication_scope(scope);
    {
        sync::ThreadLocalChangeAccumulator sink(src);
        sync::SyncCaptureScope guard(src, sink);
        rows.insert_or_assign("long", "a");
        rows.insert_or_assign("l", "b");
    }
    auto request = a.make_scoped_push_request(scope.scope_id, 1, 2);
    MDBXC_TEST_ASSERT(request.batches.size() == 2);
    const auto valid = request;
    request.batches[1].ops[0].storage_key = {'l'};
    const auto failure = b.handle_scoped_push(request);
    MDBXC_TEST_ASSERT(!failure.ok && !failure.error_retryable && copy.empty());
    MDBXC_TEST_ASSERT(failure.error == "physical_key_mismatch" && b.scoped_applied_sequence(scope.scope_id) == 0);
    MDBXC_TEST_ASSERT(b.handle_scoped_push(valid).ok);
    expect(copy, "long", "b");

    auto target = open(path + "-import", tracked);
    sync::SyncEngine engine(target);
    engine.initialize_local_identity(replica, db);
    Map prior(target, "rows");
    prior.insert_or_assign("original", "keep");
    sync::FullSnapshotChunk chunk;
    chunk.source_node_id = writer;
    chunk.source_db_uuid = db;
    chunk.snapshot_id = "equivalent-rows";
    chunk.replacement_scope = sync::FullSnapshotScope::ManifestOnly;
    sync::FullSnapshotManifestEntry entry;
    entry.dbi_name = "rows";
    chunk.manifest.push_back(entry);
    chunk.batch.origin_node_id = writer;
    chunk.batch.version = sync::ChangeBatchCodec::batch_version();
    chunk.batch.seq = 0;
    sync::ChangeOp clear;
    clear.dbi_name = "rows";
    clear.op_type = sync::ChangeOpType::ClearTable;
    chunk.batch.ops.push_back(clear);
    chunk.batch.ops.push_back(valid.batches[0].ops[0]);
    chunk.batch.ops.push_back(request.batches[1].ops[0]);
    bool occupied = false;
    try { (void)engine.apply_full_snapshot_chunk(chunk); }
    catch (const std::logic_error& error) {
        occupied = std::string(error.what()).find("destination DBI is not empty") != std::string::npos;
    }
    MDBXC_TEST_ASSERT(occupied);
    expect(prior, "original", "keep");
    engine.discard_full_snapshot_import();
    prior.clear();
    chunk.snapshot_id = "empty-target";
    bool rejected = false;
    try { (void)engine.apply_full_snapshot_chunk(chunk); }
    catch (const std::runtime_error& error) {
        rejected = std::string(error.what()) == "Snapshot physical key mismatch";
    }
    MDBXC_TEST_ASSERT(rejected && !engine.applied_cursor().last_seq_for(writer));
    MDBXC_TEST_ASSERT(prior.empty());
    engine.discard_full_snapshot_import();
    chunk.snapshot_id = "clean-target";
    chunk.batch.ops.pop_back();
    MDBXC_TEST_ASSERT(engine.apply_full_snapshot_chunk(chunk).completed);
    expect(prior, "long", "a");
}

void replicated(const std::string& path, bool tracked) {
    const sync::NodeId writer = {{1}}, replica = {{2}};
    const sync::DbId db = {{3}};
    const auto src = open(path + "-src", tracked);
    const auto dst = open(path + "-dst", tracked);
    sync::SyncEngine a(src), b(dst);
    a.initialize_local_identity(writer, db);
    b.initialize_local_identity(replica, db);
    Map rows(src, "rows", MDBX_DB_DEFAULTS), other(dst, "rows", MDBX_DB_DEFAULTS);
    {
        sync::ThreadLocalChangeAccumulator sink(src);
        sync::SyncCaptureScope guard(src, sink);
        rows.insert_or_assign("long-key", "old");
        auto txn = src->transaction();
        rows.insert_or_assign("l", "new", txn);
        rows.append(Rows{{"left-key", "one"}}, txn);
        rows.reconcile(std::map<std::string, std::string>{{"l", "two"}}, txn);
        MDBXC_TEST_ASSERT(rows.update("l", [](std::string& s) { s = "end"; }, txn));
        MDBXC_TEST_ASSERT(!rows.insert("l", "ignored", txn));
        txn.commit();
        auto aborted = src->transaction();
        MDBXC_TEST_ASSERT(rows.erase("l", aborted));
        aborted.rollback();
    }
    const auto request = a.make_push_request(1, 2);
    MDBXC_TEST_ASSERT(request.batches.size() == 2 && request.batches[1].ops.size() == 4);
    for (const auto& op : request.batches[1].ops)
        MDBXC_TEST_ASSERT(std::string(op.storage_key.begin(), op.storage_key.end()) == "long-key");
    const auto ack = b.handle_push(request);
    MDBXC_TEST_ASSERT(ack.ok && ack.receiver_have.last_seq_for(writer) == 2);
    expect(rows, "long-key", "end");
    expect(other, "long-key", "end");

    // A conflicting physical representative must reject the entire batch,
    // including the preceding insert and advancement of the applied cursor.
    auto bad = a.make_push_request(2, 2);
    auto& batch = bad.batches.front();
    batch.seq = 3;
    batch.ops.resize(2);
    batch.ops[0].storage_key = {'z'};
    batch.ops[1].storage_key = {'l'};
    for (auto kind : {sync::ChangeOpType::Put, sync::ChangeOpType::Delete}) {
        batch.ops[1].op_type = kind;
        if (kind == sync::ChangeOpType::Delete) batch.ops[1].value.clear();
        const auto denied = b.handle_push(bad);
        MDBXC_TEST_ASSERT(!denied.ok && !denied.error_retryable);
        MDBXC_TEST_ASSERT(denied.error.find("physical_key_mismatch") != std::string::npos);
        MDBXC_TEST_ASSERT(b.applied_cursor().last_seq_for(writer) == 2);
        expect(other, "long-key", "end");
        auto txn = dst->transaction();
        const auto failure = b.apply_batch_ex(txn.handle(), batch);
        MDBXC_TEST_ASSERT(failure.conflict_reason == sync::ApplyConflictReason::PhysicalKeyMismatch);
        MDBXC_TEST_ASSERT(!txn.is_active_on_this_thread());
        txn.rollback();
        expect(other, "long-key", "end");
    }

    {
        sync::ThreadLocalChangeAccumulator sink(src);
        sync::SyncCaptureScope guard(src, sink);
        MDBXC_TEST_ASSERT(rows.erase("l"));
        rows.insert_or_assign("later", "foo");
    }
    const auto del = a.make_push_request(3, 4);
    MDBXC_TEST_ASSERT(del.batches.size() == 2);
    const auto& bytes = del.batches.front().ops.front().storage_key;
    MDBXC_TEST_ASSERT(std::string(bytes.begin(), bytes.end()) == "long-key");
    MDBXC_TEST_ASSERT(b.handle_push(del).ok);
    expect(other, "later", "foo");
    dst->disconnect();
    const auto fresh = open(path + "-dst", tracked, true);
    Map reopened(fresh, "rows", MDBX_DB_DEFAULTS);
    expect(reopened, "later", "foo");
    sync::SyncEngine replay(fresh);
    MDBXC_TEST_ASSERT(replay.applied_cursor().last_seq_for(writer) == 4);
}
#endif
} // namespace

int main() {
    for (bool tracked : {false, true}) {
        const std::string prefix = tracked ? "tracked" : "untracked";
        local(prefix, tracked);
        families(prefix, tracked);
#       if MDBXC_SYNC_ENABLED
        versioned(prefix, tracked);
        scoped_and_snapshot(prefix, tracked);
        replicated(prefix, tracked);
#       endif
    }
}
