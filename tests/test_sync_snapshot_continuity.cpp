#include <mdbx_containers.hpp>
#include <mdbx_containers/sync.hpp>
#include "test_assert.hpp"

#include <functional>
#include <limits>
#include <string>

namespace {
namespace ms = mdbxc::sync;
using Map = mdbxc::KeyValueTable<std::string, std::string>;
using Connection = std::shared_ptr<mdbxc::Connection>;
using Mode = mdbxc::TransactionMode;
const ms::NodeId writer = {{1}}, reader = {{2}}, remote_a = {{3}}, remote_b = {{4}};
const ms::DbId db = {{8}};

Connection connect(const std::string& path) {
    mdbxc::Config config;
    config.pathname = path;
    config.max_dbs = 32;
    config.relative_to_exe = false;
    return mdbxc::Connection::create(config);
}

ms::FullSnapshotExportOptions complete() {
    ms::FullSnapshotExportOptions options;
    options.replacement_scope = ms::FullSnapshotScope::CompleteUserDatabase;
    return options;
}

ms::PullRequest pull(bool snapshot = false) {
    ms::PullRequest request;
    request.requester = reader;
    request.db_id = db;
    request.request_full_snapshot = snapshot;
    return request;
}

// A hub can retain independent histories. Plain handle_push() is deliberately
// not a relay, so install both the authoritative row and its log atomically.
void append_remote(const Connection& conn, const ms::NodeId& origin, std::uint64_t seq,
                   Map& table, const std::string& key, const std::string& value) {
    ms::ChangeOp op;
    op.op_type = ms::ChangeOpType::Put;
    op.dbi_name = "rows";
    op.storage_key.assign(key.begin(), key.end());
    op.value.assign(value.begin(), value.end());
    ms::ChangeBatch batch;
    batch.origin_node_id = origin;
    batch.seq = seq;
    batch.ops.push_back(op);
    auto txn = conn->transaction(Mode::WRITABLE);
    table.insert_or_assign(key, value, txn);
    ms::ChangeLogStore log(conn->env_handle());
    log.open(txn.handle());
    log.append(txn.handle(), origin, seq, ms::ChangeBatchCodec::encode(batch));
    txn.commit();
}

void test_partial_index() {
    const auto conn = connect("partial_index.mdbx");
    ms::SyncEngine source(conn, ms::ConflictPolicy::Reject, complete());
    source.initialize_local_identity(writer, db);
    Map rows(conn, "rows");
    append_remote(conn, remote_a, 1, rows, "a", "first");
    append_remote(conn, remote_a, 2, rows, "a", "second");
    append_remote(conn, remote_b, 1, rows, "b", "third");
    {
        auto txn = conn->transaction(Mode::WRITABLE);
        ms::OriginIndexStore index(conn->env_handle());
        index.open(txn.handle());
        index.clear(txn.handle());
        index.note_origin(txn.handle(), remote_a, 1u);
        txn.commit();
    }
    auto request = pull();
    request.have.last_seq_by_origin[remote_a] = 1u;
    const auto page = source.handle_pull(request);
    MDBXC_TEST_ASSERT(page.ok && page.remote_tail_known && !page.has_more);
    MDBXC_TEST_ASSERT(page.remote_tail.last_seq_for(remote_a) == 2u);
    MDBXC_TEST_ASSERT(page.remote_tail.last_seq_for(remote_b) == 1u);
    MDBXC_TEST_ASSERT(page.batches.size() == 2u);
    MDBXC_TEST_ASSERT(page.batches[0].origin_node_id == remote_a && page.batches[0].seq == 2u);
    MDBXC_TEST_ASSERT(page.batches[1].origin_node_id == remote_b && page.batches[1].seq == 1u);
    auto txn = conn->transaction(Mode::READ_ONLY);
    ms::OriginIndexStore index(conn->env_handle());
    MDBXC_TEST_ASSERT(index.open_existing(txn.handle()));
    const auto tails = index.origin_tails(txn.handle());
    MDBXC_TEST_ASSERT(tails.size() == 1u && tails.front().last_seq == 1u);
}

void test_retention() {
    test_partial_index();
    const std::string path = "retention.mdbx";
    {
        const auto conn = connect(path);
        ms::SyncEngine source(conn, ms::ConflictPolicy::Reject, complete());
        source.initialize_local_identity(writer, db);
        Map rows(conn, "rows");
        {
            ms::ThreadLocalChangeAccumulator sink(conn);
            ms::SyncCaptureScope guard(conn, sink);
            rows.insert_or_assign("local", "first");
        }
        append_remote(conn, remote_a, 1, rows, "a", "first");
        append_remote(conn, remote_a, 2, rows, "a", "second");
        append_remote(conn, remote_b, 1, rows, "b", "first");
        auto txn = conn->transaction(Mode::WRITABLE);
        ms::ChangeLogStore log(conn->env_handle());
        log.open(txn.handle());
        MDBXC_TEST_ASSERT(log.prune_up_to(txn.handle(), remote_a, 1) == 1u);
        MDBXC_TEST_ASSERT(log.origin_index_matches_changelog(txn.handle()));
        MDBXC_TEST_ASSERT(log.rebuild_origin_index(txn.handle()) == 3u);
        MDBXC_TEST_ASSERT(log.prune_up_to(txn.handle(), remote_a, 999u) == 1u);
        MDBXC_TEST_ASSERT(log.prune_up_to(txn.handle(), remote_a, 999u) == 0u);
        MDBXC_TEST_ASSERT(log.erase(txn.handle(), remote_b, 1u));
        MDBXC_TEST_ASSERT(!log.erase(txn.handle(), remote_b, 999u));
        MDBXC_TEST_ASSERT(log.prune_up_to(txn.handle(), writer, 1u) == 1u);
        MDBXC_TEST_ASSERT(log.origin_index_matches_changelog(txn.handle()));
        MDBXC_TEST_ASSERT(log.rebuild_origin_index(txn.handle()) == 3u);
        txn.commit();
    }
    const auto conn = connect(path);
    ms::SyncEngine source(conn, ms::ConflictPolicy::Reject, complete());
    source.initialize_local_identity(writer, db);
    Map rows(conn, "rows");
    {
        auto txn = conn->transaction(Mode::WRITABLE);
        ms::OriginIndexStore index(conn->env_handle());
        MDBXC_TEST_ASSERT(index.open_existing(txn.handle()));
        MDBXC_TEST_ASSERT(index.clear(txn.handle()) == 3u);
        txn.commit();
    }
    for (unsigned round = 0u; round != 2u; ++round) {
        const auto response = source.handle_pull(pull());
        MDBXC_TEST_ASSERT(!response.ok && response.batches.empty());
        MDBXC_TEST_ASSERT(response.error_code == ms::SyncResponseErrorCode::SnapshotRequired);
        MDBXC_TEST_ASSERT(response.remote_tail_known);
        MDBXC_TEST_ASSERT(response.remote_tail.last_seq_for(writer) == 1u);
        MDBXC_TEST_ASSERT(response.remote_tail.last_seq_for(remote_a) == 2u);
        MDBXC_TEST_ASSERT(response.remote_tail.last_seq_for(remote_b) == 1u);
        auto txn = conn->transaction(Mode::WRITABLE);
        ms::ChangeLogStore log(conn->env_handle());
        log.open(txn.handle());
        MDBXC_TEST_ASSERT(log.rebuild_origin_index(txn.handle()) == 3u);
        MDBXC_TEST_ASSERT(log.origin_index_matches_changelog(txn.handle()));
        txn.commit();
    }

    const auto target = connect("after_retention.mdbx");
    ms::SyncEngine replica(target);
    replica.initialize_local_identity(reader, db);
    ms::DirectSyncPeer peer(&source);
    ms::SyncWorkerOptions options;
    options.enable_full_snapshot_fallback = true;
    ms::SyncWorker worker(replica, peer, options);
    MDBXC_TEST_ASSERT(worker.run_once().ok);
    Map output(target, "rows");
    MDBXC_TEST_ASSERT(output.count() == 3u && output.at("local") == "first");
    MDBXC_TEST_ASSERT(output.at("a") == "second" && output.at("b") == "first");
    const auto cut = replica.applied_cursor();
    MDBXC_TEST_ASSERT(cut.last_seq_for(writer) == 1u && cut.last_seq_for(remote_a) == 2u);
    MDBXC_TEST_ASSERT(cut.last_seq_for(remote_b) == 1u);
    {
        ms::ThreadLocalChangeAccumulator sink(conn);
        ms::SyncCaptureScope guard(conn, sink);
        rows.insert_or_assign("local", "second");
    }
    append_remote(conn, remote_a, 3, rows, "a", "third");
    append_remote(conn, remote_b, 2, rows, "b", "second");
    MDBXC_TEST_ASSERT(worker.run_once().ok);
    MDBXC_TEST_ASSERT(output.count() == 3u && output.at("local") == "second");
    MDBXC_TEST_ASSERT(output.at("a") == "third" && output.at("b") == "second");
    const auto tail = replica.applied_cursor();
    MDBXC_TEST_ASSERT(tail.last_seq_for(writer) == 2u && tail.last_seq_for(remote_a) == 3u);
    MDBXC_TEST_ASSERT(tail.last_seq_for(remote_b) == 2u);
}

void write_fixture(MDBX_txn* txn, const char* name, std::vector<std::uint8_t> key,
                   std::vector<std::uint8_t> value) {
    MDBX_dbi dbi;
    mdbxc::check_mdbx(mdbx_dbi_open(txn, name, MDBX_CREATE, &dbi), "open fixture");
    MDBX_val k{key.data(), key.size()}, v{value.data(), value.size()};
    mdbxc::check_mdbx(mdbx_put(txn, dbi, &k, &v, MDBX_UPSERT), "write fixture");
}

void test_retention_evidence() {
    const auto conn = connect("erased.mdbx");
    ms::SyncEngine source(conn, ms::ConflictPolicy::Reject, complete());
    source.initialize_local_identity(writer, db);
    Map rows(conn, "rows");
    for (unsigned seq = 1u; seq <= 3u; ++seq) {
        append_remote(conn, remote_a, seq, rows, "a", std::to_string(seq));
    }
    {
        auto txn = conn->transaction(Mode::WRITABLE);
        ms::ChangeLogStore log(conn->env_handle());
        log.open(txn.handle());
        MDBXC_TEST_ASSERT(log.prune_up_to(txn.handle(), remote_a, 100u) == 3u);
        txn.rollback();
    }
    MDBXC_TEST_ASSERT(source.handle_pull(pull()).batches.size() == 3u);
    {
        auto txn = conn->transaction(Mode::WRITABLE);
        ms::MetaStore meta(conn->env_handle());
        meta.open(txn.handle());
        MDBXC_TEST_ASSERT(meta.changelog_floors(txn.handle()).empty());
        ms::ChangeLogStore log(conn->env_handle());
        log.open(txn.handle());
        MDBXC_TEST_ASSERT(log.erase(txn.handle(), remote_a, 2u));
        MDBXC_TEST_ASSERT(meta.changelog_floors(txn.handle()).at(remote_a) == 2u);
        txn.commit();
    }
    const auto gap = source.handle_pull(pull());
    MDBXC_TEST_ASSERT(!gap.ok && gap.error_code == ms::SyncResponseErrorCode::SnapshotRequired);
    MDBXC_TEST_ASSERT(gap.batches.empty());
    {
        auto txn = conn->transaction(Mode::WRITABLE);
        ms::ChangeLogStore log(conn->env_handle());
        log.open(txn.handle());
        MDBXC_TEST_ASSERT(log.erase(txn.handle(), remote_a, 3u));
        MDBXC_TEST_ASSERT(log.rebuild_origin_index(txn.handle()) == 1u);
        txn.commit();
    }
    const auto missing_end = source.handle_pull(pull());
    MDBXC_TEST_ASSERT(!missing_end.ok && missing_end.batches.empty());
    const auto snapshot = source.handle_pull(pull(true));
    MDBXC_TEST_ASSERT(snapshot.ok && snapshot.snapshot_chunk.source_tail.last_seq_for(remote_a) == 3u);

    {
        auto txn = conn->transaction(Mode::WRITABLE);
        ms::OriginIndexStore origins(conn->env_handle());
        origins.open(txn.handle());
        origins.note_origin(txn.handle(), remote_b, 9u);
        txn.commit();
    }
    bool refused = false;
    try {
        (void)source.handle_pull(pull(true));
    } catch (const std::logic_error&) {
        refused = true;
    }
    MDBXC_TEST_ASSERT(refused);
}

void test_malformed_evidence() {
    for (unsigned kind = 0u; kind < 5u; ++kind) {
        const auto conn = connect("evidence_" + std::to_string(kind) + ".mdbx");
        ms::SyncEngine source(conn, ms::ConflictPolicy::Reject, complete());
        source.initialize_local_identity(writer, db);
        Map rows(conn, "rows");
        auto txn = conn->transaction(Mode::WRITABLE);
        std::vector<std::uint8_t> key(remote_a.begin(), remote_a.end());
        if (kind == 0u) {
            write_fixture(txn.handle(), "_mdbxc_meta", {0x04u}, {1u});
        } else if (kind == 1u || kind == 2u) {
            if (kind == 2u) key.clear();
            key.insert(key.begin(), 0x06u);
            write_fixture(txn.handle(), "_mdbxc_meta", key, {2u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u});
        } else {
            if (kind == 3u) key.resize(5u);
            write_fixture(txn.handle(), "_mdbxc_applied", key, std::vector<std::uint8_t>(
                kind == 3u ? 8u : 7u, 1u));
        }
        txn.commit();
        bool refused = false;
        try {
            (void)source.handle_pull(pull(true));
        } catch (const std::runtime_error&) {
            refused = true;
        }
        MDBXC_TEST_ASSERT(refused);
    }
}

} // namespace

int main() {
    test_retention_evidence();
    test_malformed_evidence();
    test_retention();
}
