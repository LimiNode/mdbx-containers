#include "test_assert.hpp"
#include <mdbx.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <future>
#include <iostream>
#include <utility>

namespace probe {

// One translation unit: keep real native transactions and DBI opens. Never
// let a regression pass a live reader to the real environment close.
const auto timeout = std::chrono::seconds(10);
std::atomic<bool> protect_close(false);
std::atomic<int> close_attempts(0);
thread_local unsigned read_begins = 0;
thread_local bool fail_open = false;

struct Gate {
    Gate() { protect_close = true; }
    ~Gate() { protect_close = false; }
    std::promise<void> entered;
    std::promise<void> resume;
};
thread_local Gate* gate = nullptr;

int begin(MDBX_env* env, MDBX_txn* parent, MDBX_txn_flags_t flags, MDBX_txn** out) {
    if (flags & MDBX_TXN_RDONLY) ++read_begins;
    return mdbx_txn_begin(env, parent, flags, out);
}

int open(MDBX_txn* txn, const char* name, MDBX_db_flags_t flags, MDBX_dbi* out) {
    const int rc = mdbx_dbi_open(txn, name, flags, out);
    if (rc != MDBX_SUCCESS || !name || std::strcmp(name, "_mdbxc_changelog") != 0) return rc;
    if (fail_open) return MDBX_EIO;
    if (gate) {
        MDBXC_TEST_ASSERT(mdbx_txn_flags(txn) & MDBX_TXN_RDONLY);
        auto resume = gate->resume.get_future();
        gate->entered.set_value();
        MDBXC_TEST_ASSERT(resume.wait_for(timeout) == std::future_status::ready);
        gate = nullptr;
    }
    return rc;
}

int close(MDBX_env* env) {
    if (protect_close) {
        ++close_attempts;
        return MDBX_BUSY;
    }
    return mdbx_env_close(env);
}

int count_reader(void* ctx, int, int, mdbx_pid_t, mdbx_tid_t, std::uint64_t id,
                 std::uint64_t, std::size_t, std::size_t) noexcept {
    if (id && id != UINT64_MAX) ++*static_cast<int*>(ctx);
    return 0;
}

int active_readers(MDBX_env* env) {
    int count = 0;
    const int rc = mdbx_reader_list(env, &count_reader, &count);
    MDBXC_TEST_ASSERT(rc == MDBX_SUCCESS || rc == MDBX_RESULT_TRUE);
    return count;
}

} // namespace probe

#define mdbx_txn_begin probe::begin
#define mdbx_dbi_open probe::open
#define mdbx_env_close probe::close
#include <mdbx_containers/tables.hpp>
#include <mdbx_containers/sync.hpp>
#undef mdbx_env_close
#undef mdbx_dbi_open
#undef mdbx_txn_begin

namespace {
namespace sync = mdbxc::sync;
using mdbxc::TransactionMode;
using namespace std::chrono;

void expect_refused(sync::SyncEngine& engine, const sync::PullRequest& request) {
    bool rejected = false;
    const unsigned before = probe::read_begins;
    try {
        engine.handle_pull(request);
    } catch (const std::logic_error&) {
        rejected = true;
    }
    MDBXC_TEST_ASSERT(rejected && probe::read_begins == before);
}

void test_pull() {
    mdbxc::Config config;
    config.pathname = "managed-pull.mdbx";
    config.max_dbs = 32;
    const auto conn = mdbxc::Connection::create(config);
    sync::PullRequest request;
    request.requester = {{2}};
    request.db_id = {{3}};
    const sync::NodeId origin = {{1}};
    {
        sync::SyncEngine engine(conn);
        auto missing_id = request;
        missing_id.db_id = {};
        const unsigned starts = probe::read_begins;
        const auto mismatch = engine.handle_pull(missing_id);
        MDBXC_TEST_ASSERT(!mismatch.ok && mismatch.error_code == sync::SyncResponseErrorCode::DbIdMismatch);
        MDBXC_TEST_ASSERT(probe::read_begins == starts);
        // An older environment may have identity but no changelog yet.
        {
            auto writer = conn->transaction(TransactionMode::WRITABLE);
            sync::MetaStore meta(conn->env_handle());
            meta.open(writer.handle());
            meta.set_db_uuid(writer.handle(), request.db_id);
            writer.commit();
        }
        const auto empty = engine.handle_pull(request);
        MDBXC_TEST_ASSERT(empty.ok && empty.batches.empty() && empty.remote_tail_known);
        engine.initialize_local_identity(origin, request.db_id);

        mdbxc::KeyValueTable<int, int> rows(conn, "rows");
        sync::ThreadLocalChangeAccumulator sink(conn);
        sync::SyncCaptureScope capture(conn, sink);
        rows.insert_or_assign(1, 10);
        for (auto mode : {TransactionMode::READ_ONLY, TransactionMode::WRITABLE}) {
            auto caller = conn->transaction(mode);
            expect_refused(engine, request);
            MDBXC_TEST_ASSERT(conn->owns_active_transaction(caller));
        }
        auto bad = request;
        bad.max_single_batch_bytes = 1;
        const auto failed = engine.handle_pull(bad);
        MDBXC_TEST_ASSERT(!failed.ok && failed.error_code == sync::SyncResponseErrorCode::BatchTooLarge);
        MDBXC_TEST_ASSERT(probe::active_readers(conn->env_handle()) == 0);
        probe::fail_open = true;
        bool threw = false;
        try {
            engine.handle_pull(request);
        } catch (const mdbxc::MdbxException& error) {
            threw = error.error_code() == MDBX_EIO;
        }
        probe::fail_open = false;
        MDBXC_TEST_ASSERT(threw && probe::active_readers(conn->env_handle()) == 0);
        const auto before = engine.handle_pull(request);
        MDBXC_TEST_ASSERT(before.ok && before.batches.size() == 1);
        const auto bytes = sync::TransportMessageCodec::encode_pull_response(before);

        probe::Gate gate;
        auto entered = gate.entered.get_future();
        auto pull = std::async(std::launch::async, [&gate, &engine, &request, conn]() {
            probe::gate = &gate;
            probe::read_begins = 0;
            auto response = engine.handle_pull(request);
            MDBXC_TEST_ASSERT(probe::active_readers(conn->env_handle()) == 0);
            return std::make_pair(std::move(response), probe::read_begins);
        });
        MDBXC_TEST_ASSERT(entered.wait_for(probe::timeout) == std::future_status::ready);
        MDBXC_TEST_ASSERT(probe::active_readers(conn->env_handle()) == 1);
        rows.insert_or_assign(2, 20);
        auto disconnect = std::async(std::launch::async, [conn]() {
            try {
                conn->disconnect();
            } catch (const mdbxc::MdbxException& error) {
                return error.error_code() == MDBX_BUSY;
            }
            return false;
        });
        bool timed_out = false;
        try {
            timed_out = !conn->shutdown_for(milliseconds(0));
        } catch (const mdbxc::MdbxException& error) {
            // The unfixed path reaches the intercepted native close.
            MDBXC_TEST_ASSERT(error.error_code() == MDBX_BUSY);
        }
        const bool busy = disconnect.get();
        gate.resume.set_value();
        const auto page = pull.get();
        MDBXC_TEST_ASSERT(probe::close_attempts == 0);
        MDBXC_TEST_ASSERT(busy && timed_out && conn->is_connected());
        MDBXC_TEST_ASSERT(page.second == 1);
        MDBXC_TEST_ASSERT(probe::active_readers(conn->env_handle()) == 0);
        MDBXC_TEST_ASSERT(sync::TransportMessageCodec::encode_pull_response(page.first) == bytes);
        expect_refused(engine, request);
    }
    MDBXC_TEST_ASSERT(conn->shutdown_for(seconds(2)) && !conn->is_connected());
    conn->connect();
    {
        sync::SyncEngine reopened(conn);
        const auto page = reopened.handle_pull(request);
        MDBXC_TEST_ASSERT(page.ok && page.batches.size() == 2);
    }
    conn->disconnect();
}
} // namespace

int main() {
    try {
        test_pull();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
