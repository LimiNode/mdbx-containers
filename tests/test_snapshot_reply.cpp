#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/sync/transport.hpp>
#include "test_assert.hpp"
#include <chrono>
#include <future>
#include <thread>

namespace {
namespace ms = mdbxc::sync;
using Bytes = std::vector<std::uint8_t>;

struct Fixture {
    std::shared_ptr<mdbxc::Connection> conn;
    ms::SyncEngine engine;
    ms::PullRequest start;

    static std::shared_ptr<mdbxc::Connection> open(const char* path) {
        mdbxc::Config config;
        config.pathname = path;
        config.max_dbs = 32;
        return mdbxc::Connection::create(config);
    }

    explicit Fixture(const char* path) : conn(open(path)), engine(conn) {
        start.requester[0] = 2;
        start.db_id[0] = 3;
        start.request_full_snapshot = true;
        start.max_bytes = 1;
        ms::NodeId writer{};
        writer[0] = 1;
        engine.initialize_local_identity(writer, start.db_id);
        mdbxc::KeyValueTable<std::string, std::string> rows(conn, "rows");
        rows.insert_or_assign("one", std::string(4096, 'a'));
        rows.insert_or_assign("two", std::string(4096, 'b'));
        configure();
    }

    void configure(unsigned slots = 1, unsigned seconds = 300) {
        ms::FullSnapshotExportOptions options;
        options.replacement_scope = ms::FullSnapshotScope::CompleteUserDatabase;
        options.max_active_sessions = slots;
        options.session_idle_timeout = std::chrono::seconds(seconds);
        engine.set_full_snapshot_export_options(options);
    }
};

Bytes encode(const ms::PullRequest& req, bool logical) {
    if (!logical) return ms::TransportMessageCodec::encode_pull_request(req);
    ms::LogicalRecoveryRequest recovery;
    recovery.db_id = req.db_id;
    recovery.requester = req.requester;
    recovery.snapshot_id = req.full_snapshot_id;
    recovery.continuation = req.full_snapshot_continuation;
    recovery.max_bytes = req.max_bytes;
    return ms::LogicalRecoveryProtocolCodec::encode_request(recovery);
}

Bytes dispatch(ms::SyncEngine& engine, const Bytes& body, bool logical, bool http, bool fail) {
    ms::CodecBounds bounds;
    if (fail) bounds.max_snapshot_chunk_bytes = 1;
    if (http) {
        ms::HttpSyncRequest request;
        request.method = ms::HttpSyncRoutes::method_post();
        request.content_type = ms::HttpSyncRoutes::content_type();
        request.target = logical ? ms::HttpSyncRoutes::logical_recovery_target() :
                                   ms::HttpSyncRoutes::pull_target();
        request.body = body;
        const auto response = ms::HttpSyncServer(engine, bounds).handle(request);
        MDBXC_TEST_ASSERT(response.status_code == (fail ? 500u : 200u));
        if (fail) MDBXC_TEST_ASSERT(response.error.find("max_snapshot_chunk_bytes") != std::string::npos);
        return response.body;
    }
    try {
        auto result = ms::WebSocketSyncServer(engine, bounds).handle_binary_message(body);
        MDBXC_TEST_ASSERT(!fail);
        return result;
    } catch (const std::length_error& error) {
        MDBXC_TEST_ASSERT(fail && std::string(error.what()).find("max_snapshot_chunk_bytes") != std::string::npos);
        return {};
    }
}

ms::FullSnapshotChunk decode(const Bytes& bytes, bool logical) {
    if (logical) {
        auto reply = ms::LogicalRecoveryProtocolCodec::decode_response(bytes);
        MDBXC_TEST_ASSERT(reply.ok);
        return reply.snapshot_chunk;
    }
    auto reply = ms::TransportMessageCodec::decode_pull_response(bytes);
    MDBXC_TEST_ASSERT(reply.ok && reply.is_full_snapshot);
    return reply.snapshot_chunk;
}

void representation(Fixture& f, bool logical, bool http) {
    f.configure();
    const auto request = encode(f.start, logical);
    for (int attempt = 0; attempt < 2; ++attempt)
        dispatch(f.engine, request, logical, http, true);

    auto page = decode(dispatch(f.engine, request, logical, http, false), logical);
    MDBXC_TEST_ASSERT(page.has_more && page.chunk_index == 0);
    auto next = f.start;
    next.full_snapshot_id = page.snapshot_id;
    next.full_snapshot_continuation = page.continuation;
    const auto resume = encode(next, logical);
    dispatch(f.engine, resume, logical, http, true);
    auto retry = dispatch(f.engine, resume, logical, http, false);
    MDBXC_TEST_ASSERT(decode(retry, logical).chunk_index == 1);
    MDBXC_TEST_ASSERT(dispatch(f.engine, resume, logical, http, false) == retry);

    f.configure();
    auto single = f.start;
    single.max_bytes = 32768;
    for (int i = 0; i < 2; ++i) {
        const auto bytes = dispatch(f.engine, encode(single, logical), logical, http, false);
        MDBXC_TEST_ASSERT(!decode(bytes, logical).has_more);
    }
}

void competing_starts(Fixture& f) {
    f.configure(2);
    auto first = f.engine.handle_pull(f.start);
    MDBXC_TEST_ASSERT(first.ok && first.has_more);
    {
        ms::detail::SnapshotReply pending(f.engine);
        auto second = pending.pull(f.start);
        MDBXC_TEST_ASSERT(second.ok && second.has_more);
        auto premature = f.start;
        premature.full_snapshot_id = second.snapshot_chunk.snapshot_id;
        premature.full_snapshot_continuation = second.snapshot_chunk.continuation;
        MDBXC_TEST_ASSERT(f.engine.handle_pull(premature).error_code ==
                          ms::SyncResponseErrorCode::SnapshotSessionInvalid);
        auto other = std::async(std::launch::async, [&f] { return f.engine.handle_pull(f.start); });
        auto busy = other.get();
        MDBXC_TEST_ASSERT(!busy.ok && busy.error_retryable &&
                          busy.error_code == ms::SyncResponseErrorCode::SnapshotSessionBusy);
        // Failure before hand-off rolls back only the unpublished second reply.
    }
    auto retry = f.engine.handle_pull(f.start);
    MDBXC_TEST_ASSERT(retry.ok && retry.has_more);
    auto next = f.start;
    next.full_snapshot_id = first.snapshot_chunk.snapshot_id;
    next.full_snapshot_continuation = first.snapshot_chunk.continuation;
    MDBXC_TEST_ASSERT(f.engine.handle_pull(next).ok);
}

void dropped_reply(Fixture& f) {
    f.configure(1, 1);
    ms::CancellationSource cancel;
    auto cancelled = f.start;
    cancelled.cancel_token = cancel.token();
    cancel.request_cancel();
    const auto denied = f.engine.handle_pull(cancelled);
    MDBXC_TEST_ASSERT(!denied.ok && denied.error_retryable);
    const auto request = encode(f.start, false);
    dispatch(f.engine, request, false, true, false); // discard a successful response
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        auto retry = f.engine.handle_pull(f.start);
        if (retry.ok) return;
        MDBXC_TEST_ASSERT(retry.error_retryable &&
                          retry.error_code == ms::SyncResponseErrorCode::SnapshotSessionBusy);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    throw std::runtime_error("Expired snapshot still occupies capacity");
}

} // namespace

int main() {
    Fixture fixture("reply.mdbx");
    for (bool logical : {false, true})
        for (bool http : {false, true})
            representation(fixture, logical, http);
    competing_starts(fixture);
    dropped_reply(fixture);
}
