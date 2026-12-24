#include "test_assert.hpp"
#include "capture_fault.hpp"
#include <mdbx_containers/KeyValueTable.hpp>
using ByteKV = mdbxc::KeyValueTable<std::string, std::string>;
using UIntKV = mdbxc::KeyValueTable<std::uint64_t, std::string>;
#include <mdbx_containers/sync.hpp>

#include <memory>
#include <string>
#include <vector>

namespace {

using namespace mdbxc;

MappedBytes bytes(const std::string& value) {
    return MappedBytes{reinterpret_cast<const unsigned char*>(value.data()), value.size()};
}

void exercise() {
    Config cfg;
    cfg.pathname = "data/transaction-table-capture.mdbx";
    cfg.max_dbs = 24;
    sync::NodeId node{};
    node[0] = 37;
    const std::string key("k\0y", 3);
    const std::string first("\0\xff", 2);
    const std::string last("changed");
    const std::string large(1531, 'f');
    const std::string lost(61, 'x');
    {
        const auto conn = Connection::create(cfg);
        {
            sync::MetaStore meta(conn->env_handle());
            auto txn = conn->transaction();
            meta.open(txn.handle());
            meta.set_node_id(txn.handle(), node);
            txn.commit();
        }
        sync::ThreadLocalChangeAccumulator sink(conn);
        sync::SyncCaptureScope capture(conn, sink);
        auto txn = conn->transaction();
        ByteKV::create_only(conn, "bytes", txn, {{key, first}});
        txn.commit();
        auto reader = conn->transaction(TransactionMode::READ_ONLY);
        auto table = ByteKV::open_existing(conn, "bytes", reader);
        reader.commit();
        txn.begin();
        MDBXC_TEST_ASSERT(!table.insert_bytes(bytes(key), bytes("duplicate"), txn));
        MDBXC_TEST_ASSERT(table.store_bytes(bytes(key), bytes(last), txn));
        MDBXC_TEST_ASSERT(table.store_bytes(bytes("gone"), MappedBytes{}, txn));
        MDBXC_TEST_ASSERT(table.erase("gone", txn));
        MDBXC_TEST_ASSERT(!table.erase("gone", txn));
        txn.commit();
        for (unsigned i = 0; i != 3; ++i) {
            txn.begin();
            // The sizes isolate copying of a post-mutation key or value.
            if (i == 2) MDBXC_TEST_ASSERT(table.insert_bytes(bytes(lost), bytes(first), txn));
            const auto before = table.count(txn);
            g_fault_size = i == 1 ? large.size() : lost.size();
            g_fault_remaining = 1;
            bool failed = false;
            try {
                if (i == 2) table.erase(lost, txn);
                else table.insert_bytes(bytes(lost), bytes(large), txn);
            } catch (const std::bad_alloc&) {
                failed = true;
            }
            g_fault_remaining = 0;
            MDBXC_TEST_ASSERT(failed && table.count(txn) == (i == 2 ? before - 1 : before + 1));
            for (int attempt = 0; attempt != 2; ++attempt) {
                bool rejected = false;
                try { txn.commit(); } catch (const std::logic_error&) { rejected = true; }
                MDBXC_TEST_ASSERT(rejected);
            }
            txn.rollback();
        }
        txn.begin();
        MDBXC_TEST_ASSERT(table.insert_bytes(bytes("after"), bytes("ok"), txn));
        txn.commit();
    }
    const auto conn = Connection::create(cfg);
    ByteKV stale(conn, "bytes", MDBX_DB_DEFAULTS);
    conn->disconnect();
    conn->connect();
    {
        sync::ThreadLocalChangeAccumulator sink(conn);
        sync::SyncCaptureScope capture(conn, sink);
        auto txn = conn->transaction();
        bool refused = false;
        try {
            stale.store_bytes(bytes(key), bytes("wrong"), txn);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        MDBXC_TEST_ASSERT(refused);
        txn.commit(); // No mutation and no fourth batch, even on commit.
    }
    sync::ChangeLogStore log(conn->env_handle());
    {
        auto txn = conn->transaction();
        log.open(txn.handle());
        txn.commit();
    }
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    auto rows = ByteKV::open_existing(conn, "bytes", read);
    ReadBudget budget(ReadLimits{});
    const auto verify = [&last](MappedBytes value) {
        return std::string(reinterpret_cast<const char*>(value.data), value.size) == last;
    };
    MDBXC_TEST_ASSERT(rows.count(read) == 2);
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes(key), budget, verify, read) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(rows.with_bytes(bytes(lost), budget, verify, read) == ReadStatus::NotFound);
    std::vector<std::uint8_t> batch;
    MDBXC_TEST_ASSERT(log.get(read.handle(), node, 1, batch));
    const auto initial = sync::ChangeBatchCodec::decode_exact(batch);
    MDBXC_TEST_ASSERT(initial.ops.size() == 1);
    MDBXC_TEST_ASSERT(log.get(read.handle(), node, 2, batch));
    const auto changes = sync::ChangeBatchCodec::decode_exact(batch);
    MDBXC_TEST_ASSERT(changes.ops.size() == 3);
    const std::string keys[] = {key, key, "gone", "gone"};
    const std::string values[] = {first, last, "", ""};
    for (unsigned i = 0; i != 4; ++i) {
        const auto& op = i ? changes.ops[i - 1] : initial.ops[0];
        MDBXC_TEST_ASSERT(op.dbi_name == "bytes" && op.dbi_flags == 0);
        MDBXC_TEST_ASSERT(op.op_type == (i == 3 ? sync::ChangeOpType::Delete : sync::ChangeOpType::Put));
        MDBXC_TEST_ASSERT(std::string(op.storage_key.begin(), op.storage_key.end()) == keys[i]);
        MDBXC_TEST_ASSERT(std::string(op.value.begin(), op.value.end()) == values[i]);
    }
    MDBXC_TEST_ASSERT(log.get(read.handle(), node, 3, batch));
    MDBXC_TEST_ASSERT(sync::ChangeBatchCodec::decode_exact(batch).ops.size() == 1);
    MDBXC_TEST_ASSERT(!log.get(read.handle(), node, 4, batch));
}

void exercise_versioned_reconnect() {
    Config cfg;
    cfg.pathname = "data/versioned-table-reconnect.mdbx";
    cfg.max_dbs = 24;
    const auto conn = Connection::create(cfg);
    ByteKV old(conn, "versioned");
    sync::NodeId node{};
    node[0] = 37;
    sync::DbId db{};
    db[0] = 38;
    {
        sync::SyncEngine engine(conn, sync::ConflictPolicy::LastWriterWins);
        engine.initialize_local_identity(node, db);
        sync::ThreadLocalChangeAccumulator sink(conn);
        sync::SyncCaptureScope capture(conn, sink);
        sync::VersionedKeyValueTable<std::string, std::string> registered(old, sink);
    }

    conn->disconnect();
    conn->connect();
    ByteKV fresh(conn, "versioned", MDBX_DB_DEFAULTS);
    sync::ThreadLocalChangeAccumulator sink(conn);
    sync::SyncCaptureScope capture(conn, sink);
    bool refused = false;
    try {
        sync::VersionedKeyValueTable<std::string, std::string> stale(old, sink);
    } catch (const std::invalid_argument&) {
        refused = true;
    }
    MDBXC_TEST_ASSERT(refused && fresh.empty());

    sync::VersionedKeyValueTable<std::string, std::string> current(fresh, sink);
    MDBXC_TEST_ASSERT(current.insert_or_assign("id", "fresh", {1}) ==
                      sync::VersionedWriteResult::Applied);
    MDBXC_TEST_ASSERT(fresh.at("id") == "fresh");
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    sync::ChangeLogStore log(conn->env_handle());
    log.open(read.handle());
    std::vector<std::uint8_t> batch;
    MDBXC_TEST_ASSERT(log.get(read.handle(), node, 1, batch));
    MDBXC_TEST_ASSERT(!log.get(read.handle(), node, 2, batch));
}

} // namespace

int main() {
    exercise();
    exercise_versioned_reconnect();
}
