/**
 * \ingroup mdbxc_examples
 * \brief SyncNodeSession, capture, and remote apply observer hooks.
 *
 * This example keeps DirectSyncPeer so the application-facing lifecycle is
 * visible without socket setup:
 *   - primary writes are captured for the session lifetime;
 *   - replica SyncWorker runs in the background through SyncNodeSession;
 *   - the replica connection reports committed remote apply through
 *     ISyncApplyObserver.
 *
 * Example output when the two commits are delivered separately:
 *   [apply observer] generation=1 batches=1 ops=1 dbis=1 items_visible=no
 *   [apply observer] generation=2 batches=1 ops=1 dbis=1 items_visible=yes
 *   [replica] item 1=alpha item 2=beta
 *   OK: sync_21_worker_guard_apply_hooks
 * A single pull may instead deliver both batches in one apply notification.
 * Run with --single-batch to force the two-notification path.
 */

#include "sync_example_utils.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

namespace {

class ConsoleApplyObserver : public mdbxc::sync::ISyncApplyObserver {
public:
    ConsoleApplyObserver(
            std::shared_ptr<mdbxc::Connection> replica_conn,
            const mdbxc::KeyValueTable<int, std::string>& replica_items)
        : m_replica_conn(replica_conn), m_replica_items(replica_items) {}

    void on_sync_apply_committed(
            const mdbxc::sync::SyncApplyEvent& event) override {
        bool items_visible = false;
        std::exception_ptr read_error;
        try {
            // Read both values in one snapshot on the callback thread.
            auto reader = m_replica_conn->transaction(
                mdbxc::TransactionMode::READ_ONLY);
            std::string one;
            std::string two;
            items_visible =
                m_replica_items.try_get(1, one, reader) && one == "alpha" &&
                m_replica_items.try_get(2, two, reader) && two == "beta";
        } catch (...) {
            // A missing value is normal while catching up; a read error is not.
            read_error = std::current_exception();
        }

        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_last_generation = event.generation;
            if (!items_visible) m_saw_partial = true;
            m_items_visible = items_visible;
            if (read_error) m_read_error = read_error;
            std::printf(
                "[apply observer] generation=%llu batches=%zu ops=%zu "
                "dbis=%zu items_visible=%s\n",
                static_cast<unsigned long long>(event.generation),
                event.applied_batches,
                event.applied_ops,
                event.affected_dbi_names.size(),
                items_visible ? "yes" : "no");
        }
        m_changed.notify_all();
    }

    bool wait_for_items(std::chrono::milliseconds timeout) const {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_changed.wait_for(
            lock, timeout, [this] { return m_items_visible || m_read_error; });
        if (m_read_error) std::rethrow_exception(m_read_error);
        return m_items_visible;
    }

    std::uint64_t last_generation() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_last_generation;
    }

    bool saw_partial() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_saw_partial;
    }

private:
    mutable std::mutex m_mutex;
    mutable std::condition_variable m_changed;
    std::shared_ptr<mdbxc::Connection> m_replica_conn;
    const mdbxc::KeyValueTable<int, std::string>& m_replica_items;
    std::uint64_t m_last_generation = 0;
    bool m_items_visible = false;
    bool m_saw_partial = false;
    std::exception_ptr m_read_error;
};

} // namespace

int main(int argc, char** argv) {
    const bool single_batch =
        argc == 2 && std::string(argv[1]) == "--single-batch";
    if (argc != 1 && !single_batch) {
        std::fprintf(stderr, "Usage: %s [--single-batch]\n", argv[0]);
        return 2;
    }
    const std::string primary_path = "sync_21_primary.mdbx";
    const std::string replica_path = "sync_21_replica.mdbx";

    sync_example::cleanup(primary_path);
    sync_example::cleanup(replica_path);

    std::shared_ptr<mdbxc::Connection> primary_conn;
    std::shared_ptr<mdbxc::Connection> replica_conn;

    try {
        const mdbxc::sync::NodeId primary_node =
            sync_example::make_node(0x21);
        const mdbxc::sync::NodeId replica_node =
            sync_example::make_node(0x22);
        const mdbxc::sync::NodeId db_id =
            sync_example::make_node(0xD1);

        primary_conn = sync_example::open(primary_path);
        replica_conn = sync_example::open(replica_path);

        mdbxc::sync::SyncEngine primary_engine(primary_conn);
        mdbxc::sync::SyncEngine replica_engine(replica_conn);
        primary_engine.initialize_local_identity(primary_node, db_id);
        replica_engine.initialize_local_identity(replica_node, db_id);

        mdbxc::sync::ThreadLocalChangeAccumulator capture(primary_conn);
        mdbxc::sync::DirectSyncPeer primary_peer(&primary_engine);
        mdbxc::KeyValueTable<int, std::string> primary_items(
            primary_conn, "items");
        mdbxc::KeyValueTable<int, std::string> replica_items(
            replica_conn, "items");

        mdbxc::sync::SyncWorkerOptions options;
        options.idle_interval = std::chrono::milliseconds(20);
        options.max_batches = single_batch ? 1 : 4;
        mdbxc::sync::SyncWorker worker(replica_engine, primary_peer, options);

        ConsoleApplyObserver apply_observer(replica_conn, replica_items);
        mdbxc::sync::SyncNodeSessionOptions session_options;
        session_options.capture_connection = primary_conn;
        session_options.capture_sink = &capture;
        session_options.apply_observer_connection = replica_conn;
        session_options.apply_observer = &apply_observer;

        {
            mdbxc::sync::SyncNodeSession session(worker, session_options);

            primary_items.insert_or_assign(1, "alpha");
            primary_items.insert_or_assign(2, "beta");

            // A pull can carry one or both batches. Wait for state, not for
            // a prescribed notification count.
            sync_example::require(
                apply_observer.wait_for_items(std::chrono::seconds(10)),
                "observer did not see both replica items through the table API");
        }

        {
            // The session has stopped the worker and drained callbacks.
            sync_example::require(
                !single_batch || apply_observer.saw_partial(),
                "expected an intermediate apply before the second item");
            auto reader = replica_conn->transaction(
                mdbxc::TransactionMode::READ_ONLY);
            const std::string one = replica_items.at(1, reader);
            const std::string two = replica_items.at(2, reader);
            sync_example::require(one == "alpha", "replica item 1 mismatch");
            sync_example::require(two == "beta", "replica item 2 mismatch");
            sync_example::require(
                apply_observer.last_generation() ==
                    replica_conn->sync_apply_generation(),
                "observer generation mismatch");
            std::printf("[replica] item 1=%s item 2=%s\n",
                        one.c_str(), two.c_str());
        }

        sync_example::disconnect_and_cleanup(primary_conn, primary_path);
        sync_example::disconnect_and_cleanup(replica_conn, replica_path);
        std::puts("OK: sync_21_worker_guard_apply_hooks");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,
                     "sync_21_worker_guard_apply_hooks failed: %s\n",
                     e.what());
    }

    sync_example::disconnect_and_cleanup(primary_conn, primary_path);
    sync_example::disconnect_and_cleanup(replica_conn, replica_path);
    return 1;
}
