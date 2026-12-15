#include "test_assert.hpp"
#include "capture_fault.hpp"
#include <mdbx_containers/TransactionTable.hpp>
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
        TransactionTable table;
        auto txn = conn->transaction();
        MDBXC_TEST_ASSERT(table.open(conn, "bytes", TableOpenMode::CreateOnly, txn) == TableOpenStatus::Opened);
        MDBXC_TEST_ASSERT(table.insert(bytes(key), bytes(first), txn));
        MDBXC_TEST_ASSERT(!table.insert(bytes(key), bytes("duplicate"), txn));
        MDBXC_TEST_ASSERT(table.update(bytes(key), bytes(last), txn));
        MDBXC_TEST_ASSERT(!table.update(bytes("missing"), bytes(last), txn));
        MDBXC_TEST_ASSERT(table.upsert(bytes("gone"), MappedBytes{}, txn));
        MDBXC_TEST_ASSERT(table.erase(bytes("gone"), txn));
        MDBXC_TEST_ASSERT(!table.erase(bytes("gone"), txn));
        txn.commit();
        for (unsigned i = 0; i != 3; ++i) {
            txn.begin();
            MDBXC_TEST_ASSERT(table.open(conn, "bytes", TableOpenMode::Existing, txn) == TableOpenStatus::Opened);
            // The sizes isolate copying of a post-mutation key or value.
            if (i == 2) MDBXC_TEST_ASSERT(table.insert(bytes(lost), bytes(first), txn));
            const auto before = table.count(txn);
            g_fault_size = i == 1 ? large.size() : lost.size();
            g_fault_remaining = 1;
            bool failed = false;
            try {
                if (i == 2) table.erase(bytes(lost), txn);
                else table.insert(bytes(lost), bytes(large), txn);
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
        MDBXC_TEST_ASSERT(table.open(conn, "bytes", TableOpenMode::Existing, txn) == TableOpenStatus::Opened);
        MDBXC_TEST_ASSERT(table.insert(bytes("after"), bytes("ok"), txn));
        txn.commit();
    }
    const auto conn = Connection::create(cfg);
    sync::ChangeLogStore log(conn->env_handle());
    {
        auto txn = conn->transaction();
        log.open(txn.handle());
        txn.commit();
    }
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    TransactionTable rows;
    MDBXC_TEST_ASSERT(rows.open(conn, "bytes", TableOpenMode::Existing, read) == TableOpenStatus::Opened);
    ReadBudget budget(ReadLimits{});
    const auto verify = [&last](MappedBytes value) {
        return std::string(reinterpret_cast<const char*>(value.data), value.size) == last;
    };
    MDBXC_TEST_ASSERT(rows.count(read) == 2);
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes(key), budget, verify, read) == ReadStatus::Complete);
    MDBXC_TEST_ASSERT(rows.with_value_view(bytes(lost), budget, verify, read) == ReadStatus::NotFound);
    std::vector<std::uint8_t> batch;
    MDBXC_TEST_ASSERT(log.get(read.handle(), node, 1, batch));
    const auto initial = sync::ChangeBatchCodec::decode_exact(batch);
    MDBXC_TEST_ASSERT(initial.ops.size() == 4);
    const std::string keys[] = {key, key, "gone", "gone"};
    const std::string values[] = {first, last, "", ""};
    for (unsigned i = 0; i != 4; ++i) {
        const auto& op = initial.ops[i];
        MDBXC_TEST_ASSERT(op.dbi_name == "bytes" && op.dbi_flags == 0);
        MDBXC_TEST_ASSERT(op.op_type == (i == 3 ? sync::ChangeOpType::Delete : sync::ChangeOpType::Put));
        MDBXC_TEST_ASSERT(std::string(op.storage_key.begin(), op.storage_key.end()) == keys[i]);
        MDBXC_TEST_ASSERT(std::string(op.value.begin(), op.value.end()) == values[i]);
    }
    MDBXC_TEST_ASSERT(log.get(read.handle(), node, 2, batch));
    MDBXC_TEST_ASSERT(sync::ChangeBatchCodec::decode_exact(batch).ops.size() == 1);
    MDBXC_TEST_ASSERT(!log.get(read.handle(), node, 3, batch));
}

} // namespace

int main() {
    exercise();
}
