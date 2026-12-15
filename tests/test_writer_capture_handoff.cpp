#include <mdbx_containers/sync.hpp>

#include "test_assert.hpp"

#include <chrono>
#include <cstdio>
#include <exception>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using Connection = std::shared_ptr<mdbxc::Connection>;
using Raw = mdbxc::KeyValueTable<int, std::string>;
using Multi = mdbxc::sync::KeyMultiValueTableLogicalAdapter<
    int, std::string, mdbxc::sync::KeyValueLogicalInt32Codec<int>,
    mdbxc::sync::KeyValueLogicalStringCodec<std::string>>;
const mdbxc::sync::NodeId kOrigin{{1}};
const mdbxc::sync::DbId kDatabase{{2}};
const mdbxc::sync::DbId kDestination{{3}};

// No sleeps: the first writer pauses inside the real discard notification
// until the next native writer reaches the managed handoff barrier.
std::promise<void> g_writer_waiting;

void notify_writer_waiting() {
    g_writer_waiting.set_value();
}

class PausingSink : public mdbxc::sync::FullChangeSyncCaptureSink {
public:
    PausingSink(const Connection& conn, mdbxc::Transaction& first)
        : m_accumulator(conn), m_first(first) {}

    void record_change_op(MDBX_txn* txn, const mdbxc::sync::ChangeOp& op) override {
        m_accumulator.record_change_op(txn, op);
    }

    void flush_in_txn(MDBX_txn* txn) override {
        m_accumulator.flush_in_txn(txn);
    }

    void discard_txn(MDBX_txn* txn) noexcept override {
        if (++m_discards == 1) {
            m_consumed = m_first.handle() == nullptr;
            m_discarding.set_value();
            m_wait_seen = g_writer_waiting.get_future().wait_for(std::chrono::seconds(10))
                       == std::future_status::ready;
        }
        static_cast<mdbxc::sync::ISyncCaptureSink&>(m_accumulator).discard_txn(txn);
    }

    std::promise<void> m_discarding;
    unsigned m_discards = 0;
    bool m_consumed = false;
    bool m_wait_seen = false;

private:
    mdbxc::sync::ThreadLocalChangeAccumulator m_accumulator;
    mdbxc::Transaction& m_first;
};

void exercise_handoff(const mdbxc::Config& cfg) {
    auto conn = mdbxc::Connection::create(cfg);
    Raw raw(conn, "items");
    Multi::table_type table(conn, "duplicates");
    Multi multi(table, "logical.multi.v3", 3);
    mdbxc::sync::SyncEngine engine(conn);
    engine.initialize_local_identity(kOrigin, kDatabase);
    mdbxc::sync::LogicalSchemaRecord schema;
    schema.dbi_name = multi.primary_dbi();
    schema.dbi_names = multi.affected_dbis();
    schema.kind = multi.schema_ref().kind;
    schema.schema_version = multi.schema_ref().schema_version;
    engine.bind_key_multi_value_logical_capture(multi, kDestination, schema);
    auto first = conn->transaction();
    first.rollback();
    PausingSink sink(conn, first);
    mdbxc::sync::SyncCaptureScope scope(conn, sink);
    first.begin();
    raw.insert_or_assign(1, "aborted", first);
    table.insert(1, "aborted", first);
    std::exception_ptr error;
    auto discarding = sink.m_discarding.get_future();
    mdbxc::detail::writer_wait_hook_for_test() = notify_writer_waiting;
    std::thread second([&discarding, &conn, &raw, &table, &error]() {
        try {
            MDBXC_TEST_ASSERT(discarding.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
            conn->begin();
            raw.insert_or_assign(2, "committed");
            table.insert(2, "committed");
            conn->commit();
        } catch (...) {
            error = std::current_exception();
        }
    });
    mdbxc::detail::fail_next_transaction_commit_for_test(MDBX_MAP_FULL);
    int result = MDBX_SUCCESS;
    try {
        first.commit();
    } catch (const mdbxc::MdbxException& ex) {
        result = ex.error_code();
    } catch (...) {
        second.join();
        throw;
    }
    second.join();
    mdbxc::detail::writer_wait_hook_for_test() = nullptr;
    if (error) std::rethrow_exception(error);
    MDBXC_TEST_ASSERT(result == MDBX_MAP_FULL && sink.m_discards == 1);
    MDBXC_TEST_ASSERT(sink.m_consumed && sink.m_wait_seen);
    first.begin();
    raw.insert_or_assign(3, "next", first);
    table.insert(3, "next", first);
    first.commit();
}

void check_reopen(const mdbxc::Config& cfg) {
    auto conn = mdbxc::Connection::create(cfg);
    mdbxc::sync::SyncEngine engine(conn);
    MDBXC_TEST_ASSERT(engine.logical_journal_known_tail(kDestination) == 2);
    Raw raw(conn, "items");
    Multi::table_type table(conn, "duplicates");
    auto read = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(!raw.contains(1, read) && !table.contains(1, read));
    mdbxc::sync::ChangeLogStore log(conn->env_handle());
    log.open(read.handle());
    std::vector<std::uint8_t> bytes;
    for (int seq = 1; seq <= 2; ++seq) {
        const std::string expected = seq == 1 ? "committed" : "next";
        MDBXC_TEST_ASSERT(raw.at(seq + 1, read) == expected);
        MDBXC_TEST_ASSERT(table.contains(seq + 1, expected, read));
        MDBXC_TEST_ASSERT(log.get(read.handle(), kOrigin, seq, bytes));
        const auto batch = mdbxc::sync::ChangeBatchCodec::decode_exact(bytes);
        MDBXC_TEST_ASSERT(batch.seq == static_cast<std::uint64_t>(seq) && batch.ops.size() == 1);
        const auto& op = batch.ops.front();
        MDBXC_TEST_ASSERT(op.dbi_name == "items" && op.op_type == mdbxc::sync::ChangeOpType::Put);
        MDBXC_TEST_ASSERT(std::string(op.value.begin(), op.value.end()) == expected);
    }
    MDBXC_TEST_ASSERT(!log.get(read.handle(), kOrigin, 3, bytes));
}

} // namespace

int main() {
    try {
        mdbxc::Config cfg;
        cfg.pathname = "writer_handoff.mdbx";
        cfg.no_subdir = true;
        cfg.max_dbs = 32;
        exercise_handoff(cfg);
        check_reopen(cfg);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
    return 0;
}
