#include <mdbx_containers.hpp>
#include <mdbx_containers/sync.hpp>
#include "test_assert.hpp"

#include <cstdint>
#include <string>

namespace {
namespace ms = mdbxc::sync;
using Map = mdbxc::KeyValueTable<std::string, std::string>;
using Connection = std::shared_ptr<mdbxc::Connection>;
using Mode = mdbxc::TransactionMode;
const ms::NodeId writer = {{1}}, reader = {{2}};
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

void test_operation_limit(bool logical, std::size_t count) {
    const std::string name = (logical ? "logical_" : "raw_") + std::to_string(count);
    const auto conn = connect(name + "_origin.mdbx");
    const auto target = connect(name + "_target.mdbx");
    ms::SyncEngine source(conn, ms::ConflictPolicy::Reject, complete());
    source.initialize_local_identity(writer, db);
    ms::SyncEngine replica(target);
    replica.initialize_local_identity(reader, db);
    Map rows(conn, "rows"), copy(target, "rows");
    {
        auto txn = conn->transaction(Mode::WRITABLE);
        for (std::size_t i = 0u; i + 1u < count; ++i) {
            rows.insert_or_assign(std::to_string(i), std::to_string(2u * i), txn);
        }
        txn.commit();
        ms::ThreadLocalChangeAccumulator sink(conn);
        ms::SyncCaptureScope guard(conn, sink);
        rows.insert_or_assign(std::to_string(count - 1u), std::to_string(2u * (count - 1u)));
    }

    auto request = pull(true);
    request.max_bytes = request.max_single_batch_bytes;
    std::size_t operations = 0u;
    std::uint64_t pages = 0u;
    for (;;) {
        ms::FullSnapshotChunk chunk;
        ms::LogicalRecoveryBaseline baseline;
        if (logical) {
            ms::LogicalRecoveryRequest recovery;
            recovery.db_id = request.db_id;
            recovery.requester = request.requester;
            recovery.snapshot_id = request.full_snapshot_id;
            recovery.continuation = request.full_snapshot_continuation;
            recovery.max_bytes = request.max_bytes;
            const auto response = source.handle_logical_recovery(recovery);
            MDBXC_TEST_ASSERT(response.ok && response.has_baseline != response.has_more);
            const auto decoded = ms::LogicalRecoveryProtocolCodec::decode_response(
                ms::LogicalRecoveryProtocolCodec::encode_response(response));
            chunk = decoded.snapshot_chunk;
            baseline = decoded.baseline;
        } else {
            const auto response = source.handle_pull(request);
            MDBXC_TEST_ASSERT(response.ok && response.is_full_snapshot);
            chunk = ms::TransportMessageCodec::decode_pull_response(
                ms::TransportMessageCodec::encode_pull_response(response)).snapshot_chunk;
        }
        MDBXC_TEST_ASSERT(chunk.chunk_index == pages++);
        MDBXC_TEST_ASSERT(chunk.batch.ops.size() == (operations == 0u
            ? 10000u : count + 1u - operations));
        operations += chunk.batch.ops.size();
        MDBXC_TEST_ASSERT(chunk.has_more == (operations < count + 1u));
        const auto imported = logical
            ? replica.apply_logical_recovery_chunk(chunk, chunk.has_more ? nullptr : &baseline)
            : replica.apply_full_snapshot_chunk(chunk);
        MDBXC_TEST_ASSERT(imported.completed != chunk.has_more);
        if (!chunk.has_more) break;
        MDBXC_TEST_ASSERT(copy.count() == 0u && replica.applied_cursor().is_empty_for(writer));
        request.full_snapshot_id = chunk.snapshot_id;
        request.full_snapshot_continuation = chunk.continuation;
    }
    MDBXC_TEST_ASSERT(pages == (count == 9999u ? 1u : 2u));
    MDBXC_TEST_ASSERT(operations == count + 1u && copy.count() == count);
    MDBXC_TEST_ASSERT(replica.applied_cursor().last_seq_for(writer) == 1u);
    auto read = target->transaction(Mode::READ_ONLY);
    for (std::size_t i = 0u; i < count; ++i) {
        MDBXC_TEST_ASSERT(copy.at(std::to_string(i), read) == std::to_string(2u * i));
    }
}

void test_byte_limits_and_retry() {
    const auto conn = connect("page_bytes.mdbx");
    ms::SyncEngine source(conn, ms::ConflictPolicy::Reject, complete());
    source.initialize_local_identity(writer, db);
    Map rows(conn, "rows");
    rows.insert_or_assign("k", "v");

    // Two small operations can fit together even when the first alone
    // plus the non-final continuation would exceed the same hard limit.
    auto request = pull(true);
    const auto full = source.handle_pull(request);
    MDBXC_TEST_ASSERT(full.ok && !full.has_more);
    const std::uint64_t total = ms::FullSnapshotCodec::encode(full.snapshot_chunk).size();
    request.max_single_batch_bytes = total - 1u;
    const auto short_page = source.handle_pull(request);
    MDBXC_TEST_ASSERT(!short_page.ok);
    MDBXC_TEST_ASSERT(short_page.error_code == ms::SyncResponseErrorCode::BatchTooLarge);
    request.max_single_batch_bytes = total;
    const auto exact = source.handle_pull(request);
    MDBXC_TEST_ASSERT(exact.ok && !exact.has_more);
    MDBXC_TEST_ASSERT(ms::FullSnapshotCodec::encode(exact.snapshot_chunk).size() == total);

    rows.insert_or_assign("z", std::string(4096u, 'v'));
    request = pull(true);
    request.max_bytes = 1u;
    const auto first = source.handle_pull(request);
    MDBXC_TEST_ASSERT(first.ok && first.has_more && first.snapshot_chunk.batch.ops.size() == 1u);
    request.full_snapshot_id = first.snapshot_chunk.snapshot_id;
    // Candidates considered but not issued must not be resumable.
    request.full_snapshot_continuation = request.full_snapshot_id + ":1:2";
    const auto not_issued = source.handle_pull(request);
    MDBXC_TEST_ASSERT(!not_issued.ok);
    MDBXC_TEST_ASSERT(not_issued.error_code == ms::SyncResponseErrorCode::SnapshotSessionInvalid);
    request.full_snapshot_continuation = first.snapshot_chunk.continuation;
    const auto second = source.handle_pull(request);
    MDBXC_TEST_ASSERT(second.ok && second.has_more && second.snapshot_chunk.batch.ops.size() == 1u);
    request.full_snapshot_continuation = second.snapshot_chunk.continuation;
    const auto last = source.handle_pull(request);
    MDBXC_TEST_ASSERT(last.ok && !last.has_more && last.snapshot_chunk.batch.ops.size() == 1u);
    const auto wire = ms::FullSnapshotCodec::encode(last.snapshot_chunk);
    request.max_single_batch_bytes = wire.size() - 1u;
    const auto too_small = source.handle_pull(request);
    MDBXC_TEST_ASSERT(!too_small.ok);
    MDBXC_TEST_ASSERT(too_small.error_code == ms::SyncResponseErrorCode::BatchTooLarge);
    request.max_single_batch_bytes = wire.size();
    const auto retried = source.handle_pull(request);
    MDBXC_TEST_ASSERT(retried.ok && ms::FullSnapshotCodec::encode(retried.snapshot_chunk) == wire);
}

void test_atomic_batch() {
    const std::string path = "atomic.mdbx";
    {
        const auto conn = connect(path);
        ms::SyncEngine source(conn, ms::ConflictPolicy::Reject, complete());
        source.initialize_local_identity(writer, db);
        Map rows(conn, "rows");
        ms::ThreadLocalChangeAccumulator sink(conn);
        ms::SyncCaptureScope guard(conn, sink);
        auto txn = conn->transaction(Mode::WRITABLE);
        for (std::size_t i = 0u; i < 10001u; ++i) {
            rows.insert_or_assign(std::to_string(i), "v", txn);
        }
        txn.commit();
        MDBXC_TEST_ASSERT(rows.count() == 10001u);
    }

    const auto conn = connect(path);
    ms::SyncEngine source(conn);
    source.initialize_local_identity(writer, db);
    Map rows(conn, "rows");
    MDBXC_TEST_ASSERT(rows.count() == 10001u);
    auto request = pull();
    request.max_bytes = 1u;
    const auto response = source.handle_pull(request);
    MDBXC_TEST_ASSERT(response.ok && response.batches.size() == 1u);
    MDBXC_TEST_ASSERT(response.batches.front().ops.size() == 10001u);
    MDBXC_TEST_ASSERT(response.batches.front().seq == 1u);
    ms::HttpSyncRequest query;
    query.method = ms::HttpSyncRoutes::method_post();
    query.target = ms::HttpSyncRoutes::pull_target();
    query.content_type = ms::HttpSyncRoutes::content_type();
    query.body = ms::TransportMessageCodec::encode_pull_request(request);
    ms::HttpSyncServer defaults(source);
    const auto rejected = defaults.handle(query);
    MDBXC_TEST_ASSERT(rejected.status_code == 200);
    const auto refusal = ms::TransportMessageCodec::decode_pull_response(rejected.body);
    MDBXC_TEST_ASSERT(!refusal.ok && !refusal.error_retryable && refusal.batches.empty());
    MDBXC_TEST_ASSERT(refusal.error_code == ms::SyncResponseErrorCode::BatchTooLarge);
    MDBXC_TEST_ASSERT(refusal.error.find("max_ops_per_batch") != std::string::npos);
    MDBXC_TEST_ASSERT(refusal.error.find("seq=1") != std::string::npos);
    ms::WebSocketSyncServer socket(source);
    MDBXC_TEST_ASSERT(socket.handle_binary_message(query.body) == rejected.body);

    const auto target = connect("atomic_copy.mdbx");
    ms::SyncEngine replica(target);
    replica.initialize_local_identity(reader, db);
    Map copy(target, "rows");
    class WirePeer : public ms::DirectSyncPeer {
    public:
        WirePeer(ms::SyncEngine& source, ms::WebSocketSyncServer& socket)
            : ms::DirectSyncPeer(&source), server(socket) {}
        ms::PullResponse pull(const ms::PullRequest& request) override {
            return ms::TransportMessageCodec::decode_pull_response(server.handle_binary_message(
                ms::TransportMessageCodec::encode_pull_request(request)), &bounds);
        }
        ms::WebSocketSyncServer& server;
        ms::CodecBounds bounds;
    };
    WirePeer peer(source, socket);
    const auto failed = ms::SyncWorker(replica, peer).run_once();
    MDBXC_TEST_ASSERT(!failed.ok && !failed.sync_error_retryable);
    MDBXC_TEST_ASSERT(failed.sync_error_code == ms::SyncResponseErrorCode::BatchTooLarge);
    MDBXC_TEST_ASSERT(copy.count() == 0u && replica.applied_cursor().is_empty_for(writer));

    ms::CodecBounds agreed;
    agreed.max_ops_per_batch = 10001u;
    ms::HttpSyncServer raised(source, agreed);
    const auto accepted = raised.handle(query);
    MDBXC_TEST_ASSERT(accepted.status_code == 200);
    const auto delivered = ms::TransportMessageCodec::decode_pull_response(accepted.body, &agreed);
    MDBXC_TEST_ASSERT(delivered.ok && delivered.batches.size() == 1u);
    MDBXC_TEST_ASSERT(delivered.batches.front().ops.size() == 10001u);
    ms::WebSocketSyncServer compatible(source, agreed);
    WirePeer aligned(source, compatible);
    aligned.bounds = agreed;
    const auto success = ms::SyncWorker(replica, aligned).run_once();
    MDBXC_TEST_ASSERT(success.ok && success.batches_applied == 1u);
    MDBXC_TEST_ASSERT(copy.count() == 10001u);
    MDBXC_TEST_ASSERT(replica.applied_cursor().last_seq_for(writer) == 1u);
}

void test_value_limit() {
    const auto conn = connect("page_value.mdbx");
    auto options = complete();
    options.max_active_sessions = 1u;
    ms::SyncEngine source(conn, ms::ConflictPolicy::Reject, options);
    source.initialize_local_identity(writer, db);
    Map rows(conn, "rows");
    const auto max_value = ms::CodecBounds().max_value_len;
    rows.insert_or_assign("oversized", std::string(max_value + 1u, 'v'));
    auto request = pull(true);
    request.max_bytes = 1u;
    request.max_single_batch_bytes = max_value * 2u;
    const auto refused = source.handle_pull(request);
    MDBXC_TEST_ASSERT(!refused.ok && refused.snapshot_chunk.snapshot_id.empty());
    MDBXC_TEST_ASSERT(refused.error_code == ms::SyncResponseErrorCode::BatchTooLarge);
    ms::LogicalRecoveryRequest recovery;
    recovery.db_id = db;
    recovery.requester = reader;
    recovery.max_bytes = 1u;
    recovery.max_single_batch_bytes = request.max_single_batch_bytes;
    const auto rejected = source.handle_logical_recovery(recovery);
    MDBXC_TEST_ASSERT(!rejected.ok && rejected.snapshot_chunk.snapshot_id.empty());
    MDBXC_TEST_ASSERT(rejected.error_code == ms::SyncResponseErrorCode::BatchTooLarge);
    rows.insert_or_assign("oversized", std::string(max_value, 'v'));
    request.max_bytes = request.max_single_batch_bytes;
    const auto accepted = source.handle_pull(request);
    MDBXC_TEST_ASSERT(accepted.ok && !accepted.has_more);
    MDBXC_TEST_ASSERT(accepted.snapshot_chunk.batch.ops.back().value.size() == max_value);
}

} // namespace

int main() {
    test_value_limit();
    test_atomic_batch();
    test_byte_limits_and_retry();
    for (std::size_t count : {9999u, 10000u, 10001u}) {
        test_operation_limit(false, count);
        test_operation_limit(true, count);
    }
}
