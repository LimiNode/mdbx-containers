#include <mdbx_containers/sync/transports/simple_web/HttpTransport.hpp>
#include <mdbx_containers/KeyValueTable.hpp>

#include "../test_assert.hpp"

#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <memory>
#include <string>

#if !defined(MDBXC_HAS_SIMPLE_WEB_HTTP_TRANSPORT)
#error "Simple-Web HTTP transport target must define its feature macro"
#endif

#if !MDBXC_HAS_SIMPLE_WEB_HTTP_TRANSPORT
#error "Simple-Web HTTP transport feature macro must be non-zero"
#endif

namespace {

mdbxc::sync::NodeId make_node(std::uint8_t seed) {
    mdbxc::sync::NodeId node{};
    for (int i = 0; i < 16; ++i) {
        node[i] = static_cast<std::uint8_t>(seed + i);
    }
    return node;
}

void cleanup(const std::string& path) {
    std::remove(path.c_str());
}

std::shared_ptr<mdbxc::Connection> open_env(const std::string& path) {
    mdbxc::Config config;
    config.pathname = path;
    config.no_subdir = true;
    config.max_dbs = 16;
    return mdbxc::Connection::create(config);
}

void test_http_listener_rejects_oversized_body() {
    const std::string path = "test_simple_web_http_oversized.mdbx";
    cleanup(path);

    std::shared_ptr<mdbxc::Connection> conn = open_env(path);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(make_node(0x10), make_node(0xD0));

    mdbxc::sync::HttpSyncServer server(engine);
    mdbxc::sync::simple_web::HttpSyncListenerConfig listener_config;
    listener_config.host = "127.0.0.1";
    listener_config.port = 0;
    listener_config.bounds.max_transport_message_bytes = 4;

    mdbxc::sync::simple_web::HttpSyncListener listener(
        server, listener_config);
    listener.start();

    SimpleWeb::Client<SimpleWeb::HTTP> client(
        std::string("127.0.0.1:") +
        std::to_string(static_cast<unsigned>(listener.port())));
    SimpleWeb::CaseInsensitiveMultimap headers;
    headers.emplace("Content-Type", mdbxc::sync::HttpSyncRoutes::content_type());

    const std::shared_ptr<SimpleWeb::Client<SimpleWeb::HTTP>::Response>
        response = client.request(
            "POST",
            mdbxc::sync::HttpSyncRoutes::pull_target(),
            "12345",
            headers);

    // Neither the legacy logical methods nor the isolated verified
    // endpoint may be opened by a default pull/push listener.
    for (const char* path : {mdbxc::sync::HttpSyncRoutes::logical_hello_target(),
                             mdbxc::sync::HttpSyncRoutes::logical_delivery_target(),
                             "/mdbxc/experimental/mxvo/1"}) {
        const auto missing = client.request("POST", path, "x", headers);
        MDBXC_TEST_ASSERT(std::atoi(missing->status_code.c_str()) == 404);
    }

    listener.stop();

    MDBXC_TEST_ASSERT(std::atoi(response->status_code.c_str()) == 413);
    MDBXC_TEST_ASSERT(
        response->content.string().find("max_transport_message_bytes") !=
        std::string::npos);

    conn->disconnect();
    cleanup(path);
}

void test_snapshot_encoding_failure_releases_capacity() {
    namespace ms = mdbxc::sync;
    auto conn = open_env("http-snapshot.mdbx");
    ms::FullSnapshotExportOptions options;
    options.max_active_sessions = 1;
    options.replacement_scope = ms::FullSnapshotScope::CompleteUserDatabase;
    ms::SyncEngine engine(conn, ms::ConflictPolicy::Reject, options);
    engine.initialize_local_identity(make_node(0x10), make_node(0xD0));
    mdbxc::KeyValueTable<std::string, std::string> rows(conn, "rows");
    rows.insert_or_assign("one", std::string(4096, 'a'));
    rows.insert_or_assign("two", std::string(4096, 'b'));
    ms::PullRequest request;
    request.request_full_snapshot = true;
    request.db_id = make_node(0xD0);
    request.requester = make_node(0x20);
    request.max_bytes = 5000; // clear + one row, leaving a real continuation
    const auto body = ms::TransportMessageCodec::encode_pull_request(request);

    for (bool small : {true, false}) {
        ms::CodecBounds bounds;
        if (small) bounds.max_snapshot_chunk_bytes = 1024;
        ms::HttpSyncServer handler(engine, bounds);
        ms::simple_web::HttpSyncListenerConfig config;
        config.host = "127.0.0.1";
        config.port = 0;
        ms::simple_web::HttpSyncListener listener(handler, config);
        listener.start();
        ms::simple_web::HttpSyncClient client(config.host, listener.port(), std::chrono::seconds(5));
        auto reply = client.post(ms::HttpSyncRoutes::pull_target(), ms::HttpSyncRoutes::content_type(),
                                 body, ms::CancellationToken{});
        listener.stop();
        if (small) {
            MDBXC_TEST_ASSERT(reply.status_code == 500);
        } else {
            MDBXC_TEST_ASSERT(reply.status_code == 200);
            const auto page = ms::TransportMessageCodec::decode_pull_response(reply.body);
            MDBXC_TEST_ASSERT(page.ok && page.has_more && page.snapshot_chunk.batch.ops.size() == 2);
            MDBXC_TEST_ASSERT(page.snapshot_chunk.batch.ops.back().value == std::vector<std::uint8_t>(4096, 'a'));
        }
    }
}

} // namespace

int main() {
    mdbxc::sync::simple_web::HttpSyncClientConfig config;
    config.host = "127.0.0.1";
    config.port = 18080;
    config.bounds.max_transport_message_bytes = 32;

    MDBXC_TEST_ASSERT(config.host == "127.0.0.1");
    MDBXC_TEST_ASSERT(config.port == 18080u);
    MDBXC_TEST_ASSERT(config.bounds.max_transport_message_bytes == 32u);

    mdbxc::sync::simple_web::HttpSyncListenerConfig listener_config;
    listener_config.bounds.max_transport_message_bytes = 64;
    MDBXC_TEST_ASSERT(
        listener_config.bounds.max_transport_message_bytes == 64u);

    test_http_listener_rejects_oversized_body();
    test_snapshot_encoding_failure_releases_capacity();

    return 0;
}
