#include "test_assert.hpp"
#include <cstdio>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/ValueTable.hpp>

mdbxc::Transaction activate_from_consumer(const std::shared_ptr<mdbxc::Connection>&);
bool check_from_consumer(const mdbxc::Connection&, const mdbxc::Transaction&,
                         mdbxc::TransactionActivationId);

namespace {

mdbxc::Transaction make_moved_writable_transaction(
    const std::shared_ptr<mdbxc::Connection>& conn) {
    auto txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);
    return std::move(txn);
}

} // namespace

int main() {
    mdbxc::Config cfg;
    cfg.pathname = "data/transaction_test.mdbx";
    cfg.max_dbs = 8;
    cfg.no_subdir = true;
    cfg.relative_to_exe = false;

    auto conn = mdbxc::Connection::create(cfg);
    mdbxc::KeyValueTable<int, std::string> names(conn, "txn_names");
    mdbxc::ValueTable<int> version(conn, "txn_version");

    {
        // Alternating activations cannot alias even when minted in distinct TUs.
        std::set<mdbxc::TransactionActivationId> seen;
        for (unsigned i = 0; i != 32; ++i) {
            auto txn = (i % 2) ? activate_from_consumer(conn) :
                conn->transaction(mdbxc::TransactionMode::READ_ONLY);
            const auto id = txn.activation_id();
            MDBXC_TEST_ASSERT(seen.insert(id).second && check_from_consumer(*conn, txn, id));
            txn.rollback();
            MDBXC_TEST_ASSERT(!check_from_consumer(*conn, txn, id));
        }
    }

    {
        const mdbxc::TransactionActivationId inactive{};
        auto read = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        const auto first = read.activation_id();
        const auto snapshot = mdbx_txn_id(read.handle());
        MDBXC_TEST_ASSERT(read.mode() == mdbxc::TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(read.is_active_on_this_thread() && conn->owns_active_transaction(read));
        MDBXC_TEST_ASSERT(snapshot != 0 && read.snapshot_id() == snapshot);
        auto other_cfg = cfg;
        other_cfg.pathname = "data/transaction_other.mdbx";
        const auto other = mdbxc::Connection::create(other_cfg);
        MDBXC_TEST_ASSERT(!other->owns_active_transaction(read));
        bool rejected = false;
        std::thread probe([&conn, &read, &rejected]() {
            rejected = !read.is_active_on_this_thread() && read.snapshot_id() == 0 &&
                       !conn->owns_active_transaction(read);
        });
        probe.join();
        MDBXC_TEST_ASSERT(rejected && conn->owns_active_transaction(read));
        auto* const handle = read.handle();
        read.begin();
        MDBXC_TEST_ASSERT(read.is_active(first) && !read.is_active(inactive));
        read.commit();
        MDBXC_TEST_ASSERT(read.handle() == handle && !read.is_active(first));
        MDBXC_TEST_ASSERT(!conn->owns_active_transaction(read) && read.snapshot_id() == 0);
        MDBXC_TEST_ASSERT(read.activation_id() == inactive && !read.is_active(inactive));
        read.begin();
        MDBXC_TEST_ASSERT(read.handle() == handle && mdbx_txn_id(handle) == snapshot);
        const auto second = read.activation_id();
        MDBXC_TEST_ASSERT(conn->owns_active_transaction(read) && read.snapshot_id() == snapshot);
        MDBXC_TEST_ASSERT(!read.is_active(first) && read.is_active(second));
        read.rollback();
        MDBXC_TEST_ASSERT(!read.is_active(second));
        version.set(7);
        read.begin();
        MDBXC_TEST_ASSERT(mdbx_txn_id(read.handle()) != snapshot && version.get(read) == 7);
        const auto third = read.activation_id();
        MDBXC_TEST_ASSERT(!read.is_active(first) && !read.is_active(second));
        auto moved = std::move(read);
        MDBXC_TEST_ASSERT(conn->owns_active_transaction(moved) && !conn->owns_active_transaction(read));
        MDBXC_TEST_ASSERT(read.snapshot_id() == 0 && moved.snapshot_id() != snapshot);
        MDBXC_TEST_ASSERT(moved.is_active(third) && read.activation_id() == inactive);
        read = std::move(moved);
        MDBXC_TEST_ASSERT(read.is_active(third) && moved.activation_id() == inactive);
        read.rollback();
        auto write = conn->transaction(mdbxc::TransactionMode::WRITABLE);
        const auto writer = write.activation_id();
        MDBXC_TEST_ASSERT(conn->owns_active_transaction(write));
        MDBXC_TEST_ASSERT(write.mode() == mdbxc::TransactionMode::WRITABLE);
        MDBXC_TEST_ASSERT(write.snapshot_id() == mdbx_txn_id(write.handle()));
        MDBXC_TEST_ASSERT(write.is_active(writer) && !write.is_active(third));
        write.commit();
        MDBXC_TEST_ASSERT(!write.is_active(writer));
        MDBXC_TEST_ASSERT(!conn->owns_active_transaction(write) && write.snapshot_id() == 0);
        write.begin();
        const auto next = write.activation_id();
        MDBXC_TEST_ASSERT(!write.is_active(writer) && write.is_active(next));
        write.rollback();
        MDBXC_TEST_ASSERT(!write.is_active(next));
        auto fresh = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(!fresh.is_active(first) && !fresh.is_active(writer));
    }

    {
        auto txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);

        bool nested_raii_blocked = false;
        try {
            auto nested = conn->transaction(mdbxc::TransactionMode::WRITABLE);
            (void)nested;
        } catch (const std::logic_error&) {
            nested_raii_blocked = true;
        }
        MDBXC_TEST_ASSERT(nested_raii_blocked);

        bool manual_begin_blocked = false;
        try {
            conn->begin(mdbxc::TransactionMode::WRITABLE);
        } catch (const std::logic_error&) {
            manual_begin_blocked = true;
        }
        MDBXC_TEST_ASSERT(manual_begin_blocked);

        bool table_ctor_blocked = false;
        try {
            mdbxc::KeyValueTable<int, std::string> nested_table(conn, "txn_nested_ctor");
            (void)nested_table;
        } catch (const std::logic_error&) {
            table_ctor_blocked = true;
        }
        MDBXC_TEST_ASSERT(table_ctor_blocked);

        txn.rollback();
    }

    {
        auto txn = make_moved_writable_transaction(conn);
        names.clear(txn);
        version.clear(txn);

        names.insert_or_assign(1, "one", txn);
        version.set(1, txn);
        txn.commit();

        MDBXC_TEST_ASSERT(names.at(1) == "one");
        MDBXC_TEST_ASSERT(version.get() == 1);
    }

    {
        auto read_txn = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(names.at(1, read_txn) == "one");
        MDBXC_TEST_ASSERT(version.get(read_txn) == 1);
        read_txn.commit();

        names.insert_or_assign(2, "two");
        MDBXC_TEST_ASSERT(names.at(2) == "two");
    }

    {
        const std::string stale_path = "data/transaction_stale_manual_map.mdbx";
        mdbxc::Config stale_cfg;
        stale_cfg.pathname = stale_path;
        stale_cfg.max_dbs = 2;
        stale_cfg.no_subdir = true;
        stale_cfg.relative_to_exe = false;
        auto stale_conn = mdbxc::Connection::create(stale_cfg);
        auto modified = stale_cfg;
        modified.read_only = true;
        bool rejected = false;
        try {
            stale_conn->configure(modified);
        } catch (const std::logic_error&) {
            rejected = true;
        }
        MDBXC_TEST_ASSERT(rejected && !stale_conn->is_read_only());
        stale_conn->begin(mdbxc::TransactionMode::WRITABLE);
        std::shared_ptr<mdbxc::Transaction> stale =
            stale_conn->current_txn();
        MDBXC_TEST_ASSERT(stale && stale->handle());
        stale->commit();
        MDBXC_TEST_ASSERT(!stale->handle());
        MDBXC_TEST_ASSERT(!stale_conn->current_txn());
        stale_conn->begin(mdbxc::TransactionMode::READ_ONLY);
        stale_conn->current_txn()->rollback();
        MDBXC_TEST_ASSERT(!stale_conn->current_txn());
        stale_conn->begin(mdbxc::TransactionMode::READ_ONLY);
        auto reader = stale_conn->current_txn();
        reader->commit();
        MDBXC_TEST_ASSERT(!stale_conn->current_txn());
        bool busy = false;
        try {
            stale_conn->disconnect();
        } catch (const mdbxc::MdbxException& error) {
            busy = error.error_code() == MDBX_BUSY;
        }
        MDBXC_TEST_ASSERT(busy);
        reader->begin();
        reader->rollback();
        reader.reset();
        stale_conn->begin(mdbxc::TransactionMode::WRITABLE);
        stale_conn->rollback();
        stale_conn->begin(mdbxc::TransactionMode::READ_ONLY);
        stale_conn->current_txn()->rollback();
        stale_conn->disconnect();
        stale_conn->configure(stale_cfg);
        std::remove(stale_path.c_str());
    }

    {
        const int key = 99;
        names.begin(mdbxc::TransactionMode::WRITABLE);
        names.insert_or_assign(key, "committed");
        names.commit();
        MDBXC_TEST_ASSERT(names.at(key) == "committed");
    }

    {
        const int key = 100;
        {
            auto old_txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);
            old_txn.commit();

            names.begin(mdbxc::TransactionMode::WRITABLE);
        }

        names.insert_or_assign(key, "rolled back");
        names.rollback();
        MDBXC_TEST_ASSERT(!names.contains(key));
    }

    {
        const int key = 101;
        auto txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);
        txn.commit();

        txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);
        names.insert_or_assign(key, "rolled back");
        txn.rollback();
        MDBXC_TEST_ASSERT(!names.contains(key));
    }

    {
        mdbxc::Config read_only_cfg;
        read_only_cfg.pathname = "data/read_only_table_test.mdbx";
        read_only_cfg.max_dbs = 4;
        read_only_cfg.no_subdir = true;
        read_only_cfg.relative_to_exe = false;

        {
            auto write_conn = mdbxc::Connection::create(read_only_cfg);
            mdbxc::KeyValueTable<int, std::string> write_table(write_conn, "readonly_names");
            write_table.clear();
            write_table.insert_or_assign(1, "one");
        }

        read_only_cfg.read_only = true;
        auto read_conn = mdbxc::Connection::create(read_only_cfg);
        mdbxc::KeyValueTable<int, std::string> read_table(read_conn, "readonly_names");
        MDBXC_TEST_ASSERT(read_table.at(1) == "one");
        MDBXC_TEST_ASSERT(read_table.contains(1));

        bool write_failed = false;
        try {
            read_table.insert_or_assign(2, "two");
        } catch (const mdbxc::MdbxException&) {
            write_failed = true;
        }
        MDBXC_TEST_ASSERT(write_failed);
        MDBXC_TEST_ASSERT(!read_table.contains(2));
    }

    {
        mdbxc::Config cleanup_cfg;
        cleanup_cfg.pathname = "data/transaction_cleanup_test.mdbx";
        cleanup_cfg.max_dbs = 2;
        cleanup_cfg.no_subdir = true;
        cleanup_cfg.relative_to_exe = false;

        auto cleanup_conn = mdbxc::Connection::create(cleanup_cfg);
        cleanup_conn->begin(mdbxc::TransactionMode::WRITABLE);
        std::shared_ptr<mdbxc::Transaction> held_txn = cleanup_conn->current_txn();
        MDBXC_TEST_ASSERT(held_txn);
        MDBXC_TEST_ASSERT(held_txn->handle());

        bool disconnect_failed = false;
        try {
            cleanup_conn->disconnect();
        } catch (const mdbxc::MdbxException& ex) {
            disconnect_failed = ex.error_code() == MDBX_BUSY;
        }
        MDBXC_TEST_ASSERT(disconnect_failed);
        MDBXC_TEST_ASSERT(cleanup_conn->is_connected());
        MDBXC_TEST_ASSERT(held_txn->handle());

        cleanup_conn->rollback();
        MDBXC_TEST_ASSERT(!held_txn->handle());
        cleanup_conn->disconnect();
        MDBXC_TEST_ASSERT(!cleanup_conn->is_connected());

        cleanup_conn->connect();
        MDBXC_TEST_ASSERT(cleanup_conn->is_connected());
        cleanup_conn->disconnect();
    }

    {
        mdbxc::Config reset_read_cfg;
        reset_read_cfg.pathname = "data/transaction_reset_read_test.mdbx";
        reset_read_cfg.max_dbs = 2;
        reset_read_cfg.no_subdir = true;
        reset_read_cfg.relative_to_exe = false;

        auto reset_read_conn = mdbxc::Connection::create(reset_read_cfg);
        mdbxc::KeyValueTable<int, std::string> reset_read_table(reset_read_conn, "reset_read_names");
        reset_read_table.insert_or_assign(1, "one");

        {
            auto read_txn = reset_read_conn->transaction(mdbxc::TransactionMode::READ_ONLY);
            MDBXC_TEST_ASSERT(reset_read_table.at(1, read_txn) == "one");
            read_txn.commit();
            MDBXC_TEST_ASSERT(read_txn.handle());

            bool disconnect_failed = false;
            try {
                reset_read_conn->disconnect();
            } catch (const mdbxc::MdbxException& ex) {
                disconnect_failed = ex.error_code() == MDBX_BUSY;
            }
            MDBXC_TEST_ASSERT(disconnect_failed);

            bool shutdown_failed = false;
            try {
                reset_read_conn->shutdown_for(std::chrono::milliseconds(1));
            } catch (const std::logic_error&) {
                shutdown_failed = true;
            }
            MDBXC_TEST_ASSERT(shutdown_failed);
        }

        reset_read_conn->disconnect();
        MDBXC_TEST_ASSERT(!reset_read_conn->is_connected());
    }

    {
        mdbxc::Config shutdown_cfg;
        shutdown_cfg.pathname = "data/transaction_shutdown_test.mdbx";
        shutdown_cfg.max_dbs = 2;
        shutdown_cfg.no_subdir = true;
        shutdown_cfg.relative_to_exe = false;

        auto shutdown_conn = mdbxc::Connection::create(shutdown_cfg);
        mdbxc::KeyValueTable<int, int> table(shutdown_conn, "shutdown");
        auto restart = shutdown_conn->transaction();
        restart.rollback();

        std::mutex sync_mutex;
        std::condition_variable sync_cv;
        bool worker_started = false;
        bool worker_finish = false;
        bool worker_done = false;

        std::thread worker(
            [shutdown_conn, &table, &sync_mutex, &sync_cv,
             &worker_started, &worker_finish, &worker_done]() {
                shutdown_conn->begin(mdbxc::TransactionMode::WRITABLE);
                {
                    std::lock_guard<std::mutex> lock(sync_mutex);
                    worker_started = true;
                }
                sync_cv.notify_one();

                {
                    std::unique_lock<std::mutex> lock(sync_mutex);
                    sync_cv.wait(lock, [&worker_finish]() {
                        return worker_finish;
                    });
                }

                // A timed-out shutdown still permits the admitted transaction.
                MDBXC_TEST_ASSERT(table.empty());
                shutdown_conn->rollback();
                {
                    std::lock_guard<std::mutex> lock(sync_mutex);
                    worker_done = true;
                }
                sync_cv.notify_one();
            });

        {
            std::unique_lock<std::mutex> lock(sync_mutex);
            sync_cv.wait(lock, [&worker_started]() {
                return worker_started;
            });
        }

        bool closed = shutdown_conn->shutdown_for(std::chrono::milliseconds(50));
        MDBXC_TEST_ASSERT(!closed);
        MDBXC_TEST_ASSERT(shutdown_conn->is_connected() && table.is_connected());

        bool new_txn_blocked = false;
        try {
            auto blocked_txn = shutdown_conn->transaction(mdbxc::TransactionMode::READ_ONLY);
            (void)blocked_txn;
        } catch (const std::logic_error&) {
            new_txn_blocked = true;
        }
        MDBXC_TEST_ASSERT(new_txn_blocked);

        {
            std::lock_guard<std::mutex> lock(sync_mutex);
            worker_finish = true;
        }
        sync_cv.notify_one();

        {
            std::unique_lock<std::mutex> lock(sync_mutex);
            sync_cv.wait(lock, [&worker_done]() {
                return worker_done;
            });
        }
        worker.join();

        // The worker has left, but shutdown has not yet been retried.
        bool restart_blocked = false;
        try {
            restart.begin();
        } catch (const std::logic_error&) {
            restart_blocked = true;
        }
        MDBXC_TEST_ASSERT(restart_blocked && !restart.handle());
        closed = shutdown_conn->shutdown_for(std::chrono::seconds(2));
        MDBXC_TEST_ASSERT(closed);
        MDBXC_TEST_ASSERT(!shutdown_conn->is_connected());

        shutdown_conn->connect();
        MDBXC_TEST_ASSERT(shutdown_conn->is_connected() && !table.is_connected());
        shutdown_conn->shutdown();
        MDBXC_TEST_ASSERT(!shutdown_conn->is_connected());
    }

    {
        mdbxc::Config writer_cfg;
        writer_cfg.pathname = "data/transaction_writer_wait_test.mdbx";
        writer_cfg.max_dbs = 2;
        writer_cfg.no_subdir = true;
        writer_cfg.relative_to_exe = false;

        auto writer_conn = mdbxc::Connection::create(writer_cfg);
        std::mutex writer_mutex;
        std::condition_variable writer_cv;
        bool first_writer_started = false;
        bool second_writer_attempting = false;
        bool release_first_writer = false;

        std::thread first_writer(
            [writer_conn, &writer_mutex, &writer_cv,
             &first_writer_started, &release_first_writer]() {
                writer_conn->begin(mdbxc::TransactionMode::WRITABLE);
                {
                    std::lock_guard<std::mutex> lock(writer_mutex);
                    first_writer_started = true;
                }
                writer_cv.notify_all();
                {
                    std::unique_lock<std::mutex> lock(writer_mutex);
                    writer_cv.wait(lock, [&release_first_writer]() {
                        return release_first_writer;
                    });
                }
                writer_conn->commit();
            });

        {
            std::unique_lock<std::mutex> lock(writer_mutex);
            writer_cv.wait(lock, [&first_writer_started]() {
                return first_writer_started;
            });
        }

        std::thread second_writer(
            [writer_conn, &writer_mutex, &writer_cv,
             &second_writer_attempting]() {
                {
                    std::lock_guard<std::mutex> lock(writer_mutex);
                    second_writer_attempting = true;
                }
                writer_cv.notify_all();
                writer_conn->begin(mdbxc::TransactionMode::WRITABLE);
                writer_conn->commit();
            });

        {
            std::unique_lock<std::mutex> lock(writer_mutex);
            writer_cv.wait(lock, [&second_writer_attempting]() {
                return second_writer_attempting;
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        {
            std::lock_guard<std::mutex> lock(writer_mutex);
            release_first_writer = true;
        }
        writer_cv.notify_all();

        first_writer.join();
        second_writer.join();
        writer_conn->disconnect();
    }

    std::cout << "Transaction test passed.\n";
    return 0;
}
