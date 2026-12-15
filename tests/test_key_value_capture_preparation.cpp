#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/sync.hpp>

#include "capture_fault.hpp"

#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

// These sizes distinguish the capture vector copies from the C++ setup and
// ordinary small allocations. The hook is armed only during one table call.
constexpr std::size_t kKeySize = 61;
constexpr std::size_t kValueSize = 1531;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class FixtureSink final : public mdbxc::sync::FullChangeSyncCaptureSink {
public:
    explicit FixtureSink(const std::shared_ptr<mdbxc::Connection>& connection)
        : m_accumulator(connection) {}

    void record_change_op(MDBX_txn* txn, const mdbxc::sync::ChangeOp& operation) override {
        ++records;
        if (operation.op_type == mdbxc::sync::ChangeOpType::Delete) {
            remaining_on_delete = g_fault_remaining;
        }
        if (is_rejecting) throw std::runtime_error("intentional sink failure");
        m_accumulator.record_change_op(txn, operation);
    }

    void flush_in_txn(MDBX_txn* txn) override { m_accumulator.flush_in_txn(txn); }
    void discard_txn(MDBX_txn* txn) noexcept override {
        static_cast<mdbxc::sync::ISyncCaptureSink&>(m_accumulator).discard_txn(txn);
    }

    unsigned records = 0;
    unsigned remaining_on_delete = 0;
    bool is_rejecting = false;

private:
    mdbxc::sync::ThreadLocalChangeAccumulator m_accumulator;
};

enum class Path { Explicit, Manual, Automatic };
enum class Mutation { Upsert, Insert, Append, AppendMap, Reconcile, ReconcileVector, Erase, EraseRange, Clear };

struct Case {
    const char* name;
    Path path;
    Mutation mutation;
    std::size_t fault_size;
    unsigned fault_ordinal; // Zero means reject from the sink.
    bool is_before_mutation;
    unsigned records_before_rejection;
};

void exercise(const Case& test) {
    using Table = mdbxc::KeyValueTable<std::string, std::string>;
    const std::string target(kKeySize, 't');
    const std::string value(kValueSize, 'v');
    const std::string grouped_key = "grouped";
    const std::string baseline_key = "baseline";
    const std::string after_key = "after";
    const bool is_delete = test.mutation == Mutation::Erase ||
                           test.mutation == Mutation::EraseRange ||
                           test.mutation == Mutation::Reconcile ||
                           test.mutation == Mutation::ReconcileVector ||
                           test.mutation == Mutation::Clear;
    const std::vector<std::pair<std::string, std::string>> append{
        {grouped_key, "first row"}, {target, value}
    };
    const std::map<std::string, std::string> reconcile{{baseline_key, "before"}};
    const std::map<std::string, std::string> append_map(append.begin(), append.end());
    const std::vector<std::pair<std::string, std::string>> reconcile_vector(
        reconcile.begin(), reconcile.end());

    mdbxc::Config config;
    config.pathname = std::string("capture-preparation-") + test.name + ".mdbx";
    config.no_subdir = true;
    config.max_dbs = 16;
    config.page_size = 4096;
    mdbxc::sync::NodeId node{};
    node[0] = 0xa1;

    {
        const auto connection = mdbxc::Connection::create(config);
        Table table(connection, "capture_preparation");
        if (is_delete) table.insert_or_assign(target, "seeded before capture");
        {
            mdbxc::sync::MetaStore meta(connection->env_handle());
            auto txn = connection->transaction();
            meta.open(txn.handle());
            meta.set_node_id(txn.handle(), node);
            txn.commit();
        }
        FixtureSink sink(connection);
        mdbxc::sync::SyncCaptureScope capture(connection, sink);
        table.insert_or_assign(baseline_key, "before");
        unsigned ordinal = test.fault_ordinal;
        if (test.mutation == Mutation::Reconcile || test.mutation == Mutation::ReconcileVector) {
            // Count through the last key allocation before Delete reaches the
            // sink. Key membership comparisons may also allocate before the
            // cursor key is staged. Roll back this successful calibration.
            auto probe = connection->transaction();
            const unsigned start = (std::numeric_limits<unsigned>::max)();
            g_fault_size = kKeySize;
            g_fault_remaining = start;
            if (test.mutation == Mutation::Reconcile) table.reconcile(reconcile, probe);
            else table.reconcile(reconcile_vector, probe);
            g_fault_remaining = 0;
            require(sink.records == 3 && sink.remaining_on_delete != 0, "missing probe delete");
            ordinal = start - sink.remaining_on_delete;
            require(ordinal >= 2, "missing cursor key copies");
            probe.rollback();
            sink.records = 1;
        }
        std::unique_ptr<mdbxc::Transaction> txn;
        if (test.path == Path::Manual) {
            connection->begin();
        } else if (test.path == Path::Explicit) {
            txn.reset(new mdbxc::Transaction(connection->transaction()));
        }
        MDBX_txn* handle = txn ? txn->handle() : nullptr;
        g_fault_size = test.fault_size;
        g_fault_remaining = ordinal;
        sink.is_rejecting = !ordinal;
        bool has_observed_fault = false;
        try {
            switch (test.mutation) {
            case Mutation::Upsert: table.insert_or_assign(target, value, handle); break;
            case Mutation::Insert: table.insert(target, value, handle); break;
            case Mutation::Append: table.append(append, handle); break;
            case Mutation::AppendMap: table.append(append_map, handle); break;
            case Mutation::Reconcile: table.reconcile(reconcile, handle); break;
            case Mutation::ReconcileVector: table.reconcile(reconcile_vector, handle); break;
            case Mutation::Erase: table.erase(target, handle); break;
            case Mutation::EraseRange: table.erase_range(target, target, handle); break;
            case Mutation::Clear: table.clear(handle); break;
            }
        } catch (const std::bad_alloc&) {
            has_observed_fault = g_fault_remaining == 0 && ordinal != 0;
        } catch (const std::runtime_error& error) {
            if (ordinal || std::string(error.what()) != "intentional sink failure") throw;
            has_observed_fault = true;
        }
        g_fault_remaining = 0;
        sink.is_rejecting = false;
        require(has_observed_fault, "specified capture failure was not reached");
        require(sink.records == 1u + test.records_before_rejection, "failure was at the wrong phase");

        if (test.path == Path::Automatic) {
            require(table.contains(target) == is_delete, "automatic call did not roll back");
        } else {
            require(table.contains(target, handle) == (test.is_before_mutation ? is_delete : !is_delete),
                    "unexpected target visibility in the active transaction");
            bool is_commit_blocked = false;
            try {
                if (txn) txn->commit();
                else connection->commit();
            } catch (const std::logic_error&) {
                is_commit_blocked = true;
                if (txn) txn->rollback();
            }
            require(is_commit_blocked != test.is_before_mutation, "wrong commit outcome after failure");
        }

        // Confirm that failed transactions do not poison a later transaction,
        // and that no-op insert/erase still allow a new successful commit.
        auto next = connection->transaction();
        require(!table.insert(baseline_key, "not a replacement", next), "duplicate unexpectedly inserted");
        require(!table.erase(grouped_key, next), "failed bulk put left a row");
        table.insert_or_assign(after_key, "after", next);
        next.commit();
    }

    const auto connection = mdbxc::Connection::create(config);
    Table table(connection, "capture_preparation");
    mdbxc::sync::ChangeLogStore log(connection->env_handle());
    {
        auto txn = connection->transaction();
        log.open(txn.handle());
        txn.commit();
    }
    auto txn = connection->transaction(mdbxc::TransactionMode::READ_ONLY);
    require(table.contains(target, txn) == is_delete, "failed mutation survived reopen");
    require(!table.contains(grouped_key, txn), "failed grouped mutation survived reopen");
    require(table.at(baseline_key, txn) == "before" && table.at(after_key, txn) == "after",
            "positive control writes did not survive reopen");
    std::vector<std::uint8_t> batch;
    const std::string expected_keys[]{baseline_key, after_key};
    for (std::uint64_t seq = 1; seq <= 2; ++seq) {
        require(log.get(txn.handle(), node, seq, batch), "positive capture batch missing");
        const auto decoded = mdbxc::sync::ChangeBatchCodec::decode_exact(batch);
        require(decoded.ops.size() == 1, "unexpected op count");
        const auto& op = decoded.ops.front();
        require(op.op_type == mdbxc::sync::ChangeOpType::Put &&
                    std::string(op.storage_key.begin(), op.storage_key.end()) == expected_keys[seq - 1],
                "wrong captured operation");
    }
    require(!log.get(txn.handle(), node, 3, batch), "unexpected extra capture");
}

} // namespace

int main() {
    const Case cases[]{
        {"explicit-upsert-value-copy", Path::Explicit, Mutation::Upsert, kValueSize, 1, false, 0},
        {"manual-insert-key-copy", Path::Manual, Mutation::Insert, kKeySize, 1, false, 0},
        {"automatic-upsert-value-copy", Path::Automatic, Mutation::Upsert, kValueSize, 1, false, 0},
        {"explicit-bulk-copy", Path::Explicit, Mutation::Append, kValueSize, 1, false, 1},
        {"explicit-map-copy", Path::Explicit, Mutation::AppendMap, kValueSize, 1, false, 1},
        {"explicit-erase-key-copy", Path::Explicit, Mutation::Erase, kKeySize, 1, false, 0},
        {"explicit-range-stage-copy", Path::Explicit, Mutation::EraseRange, kKeySize, 1, true, 0},
        {"explicit-range-op-copy", Path::Explicit, Mutation::EraseRange, kKeySize, 2, false, 0},
        {"explicit-reconcile-op-copy", Path::Explicit, Mutation::Reconcile, kKeySize, 2, false, 1},
        {"explicit-reconcile-vector-op-copy", Path::Explicit, Mutation::ReconcileVector, kKeySize, 2, false, 1},
        {"explicit-clear-sink-reject", Path::Explicit, Mutation::Clear, 0, 0, false, 1}
    };
    for (const auto& test : cases) {
        try {
            exercise(test);
            std::printf("PASS %s\n", test.name);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "FAIL %s: %s\n", test.name, error.what());
            return 1;
        }
    }
    return 0;
}
