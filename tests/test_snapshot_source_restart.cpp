#include "test_assert.hpp"

#include <mdbx_containers/sync.hpp>

#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace sync = mdbxc::sync;

using Table = mdbxc::KeyValueTable<std::string, std::string>;

std::shared_ptr<mdbxc::Connection> open(const std::string& path, bool read_only = false) {
    mdbxc::Config config;
    config.pathname = path;
    config.relative_to_exe = false;
    config.no_subdir = true;
    config.read_only = read_only;
    config.max_dbs = 16;
    return mdbxc::Connection::create(config);
}

sync::PullResponse fetch(sync::SyncEngine& source, const sync::PullRequest& request,
                         bool logical) {
    if (!logical) return source.handle_pull(request);

    sync::LogicalRecoveryRequest adapted;
    adapted.requester = request.requester;
    adapted.db_id = request.db_id;
    adapted.max_single_batch_bytes = request.max_single_batch_bytes;
    adapted.max_bytes = request.max_bytes;
    adapted.snapshot_id = request.full_snapshot_id;
    adapted.continuation = request.full_snapshot_continuation;
    const auto response = source.handle_logical_recovery(adapted);
    sync::PullResponse page;
    page.ok = response.ok;
    page.has_more = response.has_more;
    page.error_code = response.error_code;
    page.snapshot_chunk = response.snapshot_chunk;
    return page;
}

sync::PullResponse start(sync::SyncEngine& source, const sync::PullRequest& request,
                         bool logical) {
    const auto page = fetch(source, request, logical);
    MDBXC_TEST_ASSERT(page.ok && page.has_more && page.snapshot_chunk.chunk_index == 0u);
    return page;
}

sync::PullRequest resume(sync::PullRequest request, const sync::FullSnapshotChunk& chunk) {
    request.full_snapshot_id = chunk.snapshot_id;
    request.full_snapshot_continuation = chunk.continuation;
    return request;
}

void check_rejected(const sync::PullResponse& response) {
    MDBXC_TEST_ASSERT(!response.ok &&
                      response.error_code == sync::SyncResponseErrorCode::SnapshotSessionInvalid);
}

void exercise(const std::string& mode, bool restarted) {
    const bool logical = mode == "logical";
    const auto connection = open(mode + "-source.mdbx", restarted);
    const std::string page_file = mode + "-page-zero.bin";
    sync::NodeId writer{}, reader{};
    writer[0] = 15u;
    reader[0] = 16u;
    sync::DbId db{};
    db[0] = 17u;

    sync::FullSnapshotExportOptions options;
    if (mode == "manifest") {
        sync::FullSnapshotManifestEntry entry;
        entry.dbi_name = "records";
        options.manifest.push_back(entry);
    } else {
        options.replacement_scope = sync::FullSnapshotScope::CompleteUserDatabase;
    }
    sync::SyncEngine source(connection, sync::ConflictPolicy::Reject, options);
    sync::PullRequest request;
    request.requester = reader;
    request.db_id = db;
    request.request_full_snapshot = true;
    request.max_bytes = 1u; // Force multiple pages regardless of the ID length.
    request.max_single_batch_bytes = 8192u;

    if (!restarted) {
        source.initialize_local_identity(writer, db);
        Table rows(connection, "records");
        rows.insert_or_assign("one", "first");
        rows.insert_or_assign("two", "second");
        const auto page = start(source, request, logical);
        const auto encoded = sync::FullSnapshotCodec::encode(page.snapshot_chunk);
        std::ofstream file(page_file, std::ios::binary);
        file.write(reinterpret_cast<const char*>(encoded.data()), encoded.size());
        file.close();
        MDBXC_TEST_ASSERT(file.good());
        return;
    }

    std::ifstream file(page_file, std::ios::binary);
    MDBXC_TEST_ASSERT(file.good());
    const std::vector<std::uint8_t> encoded(
        (std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const auto prior = sync::FullSnapshotCodec::decode(encoded);
    const auto old_request = resume(request, prior);
    check_rejected(fetch(source, old_request, logical));

    // Same DB, requester, data and tail. A new read-only source must not
    // substitute its new session for the vanished one.
    const auto fresh = start(source, request, logical);
    check_rejected(fetch(source, old_request, logical));
    const auto other = start(source, request, logical);
    MDBXC_TEST_ASSERT(prior.snapshot_id != fresh.snapshot_chunk.snapshot_id);
    MDBXC_TEST_ASSERT(fresh.snapshot_chunk.snapshot_id != other.snapshot_chunk.snapshot_id);
    const auto next = fetch(source, resume(request, fresh.snapshot_chunk), logical);
    MDBXC_TEST_ASSERT(next.ok && next.snapshot_chunk.chunk_index == 1u);

    // A receiver staging page zero must reject an unrelated continuation.
    const auto replica = open(mode + "-replica.mdbx");
    sync::SyncEngine receiver(replica);
    receiver.initialize_local_identity(reader, db);
    const auto staged = logical ? receiver.apply_logical_recovery_chunk(prior)
                                : receiver.apply_full_snapshot_chunk(prior);
    MDBXC_TEST_ASSERT(!staged.completed && staged.next_chunk_index == 1u);
    bool rejected = false;
    try {
        if (logical) (void)receiver.apply_logical_recovery_chunk(next.snapshot_chunk);
        else (void)receiver.apply_full_snapshot_chunk(next.snapshot_chunk);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    MDBXC_TEST_ASSERT(rejected && receiver.applied_cursor().last_seq_by_origin.empty());
    auto txn = replica->transaction(mdbxc::TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(!mdbxc::dbi_detail::named_dbi_exists(txn.handle(), "records"));
}
} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    const std::string mode = argv[1], phase = argv[2];
    if ((mode != "manifest" && mode != "complete" && mode != "logical") ||
        (phase != "seed" && phase != "restart")) return 2;
    try {
        exercise(mode, phase == "restart");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << mode << '/' << phase << ": " << error.what() << '\n';
        return 1;
    }
}
