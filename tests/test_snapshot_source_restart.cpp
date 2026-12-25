#include "test_assert.hpp"

#include <cstddef>

namespace {
void test_snapshot_random_bytes(void* data, std::size_t size);
}

#define MDBXC_TEST_SNAPSHOT_RANDOM_BYTES test_snapshot_random_bytes
#include <mdbx_containers/sync.hpp>
#undef MDBXC_TEST_SNAPSHOT_RANDOM_BYTES

#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace sync = mdbxc::sync;

using Table = mdbxc::KeyValueTable<std::string, std::string>;

enum class RandomSource { System, Failure, Repeated };
RandomSource random_source = RandomSource::System;

void test_snapshot_random_bytes(void* data, std::size_t size) {
    if (random_source == RandomSource::Failure) {
        throw mdbxc::detail::OsRandomError("injected snapshot RNG failure");
    }
    if (random_source == RandomSource::Repeated) {
        std::memset(data, 0xab, size);
        return;
    }
    mdbxc::detail::os_random_bytes(data, size);
}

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
    page.is_full_snapshot = response.ok;
    page.error = response.error;
    page.error_code = response.error_code;
    page.error_retryable = response.error_retryable;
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

void exercise_rng_failure(sync::SyncEngine& source, const sync::PullRequest& request,
                          bool logical) {
    random_source = RandomSource::Failure;
    const auto rejected = fetch(source, request, logical);
    MDBXC_TEST_ASSERT(!rejected.ok && !rejected.error.empty());
    MDBXC_TEST_ASSERT(rejected.error_code == sync::SyncResponseErrorCode::None);
    MDBXC_TEST_ASSERT(!rejected.is_full_snapshot && !rejected.has_more &&
                      rejected.snapshot_chunk.snapshot_id.empty() &&
                      rejected.snapshot_chunk.batch.ops.empty());

    // At capacity one, another start can only succeed if neither a session
    // nor its reserved slot survived the failed attempt.
    random_source = RandomSource::System;
    const auto retry = start(source, request, logical);
    const auto next = fetch(source, resume(request, retry.snapshot_chunk), logical);
    MDBXC_TEST_ASSERT(next.ok && next.snapshot_chunk.chunk_index == 1u);
}

void exercise_rng_collision(sync::SyncEngine& source, const sync::PullRequest& request,
                            bool logical, Table& rows) {
    random_source = RandomSource::Repeated;
    const auto initial = start(source, request, logical);
    const auto continuation = resume(request, initial.snapshot_chunk);
    const auto original_next = fetch(source, continuation, logical);
    MDBXC_TEST_ASSERT(original_next.ok && original_next.snapshot_chunk.chunk_index == 1u);

    // A replacement session would materialize different rows under the same ID.
    rows.insert_or_assign("one", "changed first");
    rows.insert_or_assign("two", "changed second");
    const auto rejected = fetch(source, request, logical);
    MDBXC_TEST_ASSERT(!rejected.ok && rejected.error_retryable &&
                      rejected.error_code == sync::SyncResponseErrorCode::SnapshotSessionBusy);
    MDBXC_TEST_ASSERT(!rejected.is_full_snapshot && rejected.snapshot_chunk.snapshot_id.empty());

    const auto next = fetch(source, continuation, logical);
    MDBXC_TEST_ASSERT(next.ok && sync::FullSnapshotCodec::encode(next.snapshot_chunk) ==
                      sync::FullSnapshotCodec::encode(original_next.snapshot_chunk));
}

void exercise(const std::string& mode, const std::string& phase) {
    const bool logical = mode == "logical";
    const bool restarted = phase == "restart";
    const bool rng_failure = phase == "rng-failure";
    const bool rng_collision = phase == "rng-collision";
    const std::string source_name = (rng_failure || rng_collision)
        ? mode + "-" + phase : mode + "-source";
    const auto connection = open(source_name + ".mdbx", restarted);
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
    if (rng_failure) options.max_active_sessions = 1u;
    if (rng_collision) options.max_active_sessions = 2u;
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
        if (rng_failure) {
            exercise_rng_failure(source, request, logical);
            return;
        }
        if (rng_collision) {
            exercise_rng_collision(source, request, logical, rows);
            return;
        }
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
        (phase != "seed" && phase != "restart" &&
         phase != "rng-failure" && phase != "rng-collision")) return 2;
    try {
        exercise(mode, phase);
        return 0;
    } catch (const std::exception& error) {
        std::cerr << mode << '/' << phase << ": " << error.what() << '\n';
        return 1;
    }
}
