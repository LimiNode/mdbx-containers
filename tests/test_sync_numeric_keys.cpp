#include "test_assert.hpp"
#include "support/numeric_keys.hpp"
#include <mdbx_containers.hpp>
#include <mdbx_containers/sync.hpp>

#include <cstring>
#include <iostream>
#include <string>

namespace {
namespace sync = mdbxc::sync;

const sync::NodeId source_id = {{1}}, replica_id = {{2}}, database_id = {{3}};

std::shared_ptr<mdbxc::Connection> connect(const char* path) {
    mdbxc::Config config;
    config.pathname = path;
    config.max_dbs = 64;
    return mdbxc::Connection::create(config);
}

struct Capture {
    std::shared_ptr<mdbxc::Connection> conn;
    bool prepare_only;

    template<typename T>
    void operator()(const char* name, const std::vector<T>& keys) {
        mdbxc::KeyValueTable<T, unsigned> rows(conn, name);
        if (prepare_only) return;
        auto txn = conn->transaction();
        MDBXC_TEST_ASSERT(rows.insert(keys.front(), 0, txn));
        MDBXC_TEST_ASSERT(rows.erase(keys.front(), txn));
        for (std::size_t i = 0; i < keys.size(); ++i) {
            MDBXC_TEST_ASSERT(rows.insert(keys[i], static_cast<unsigned>(i + 1), txn));
        }
        txn.commit();
    }
};

struct Verify {
    std::shared_ptr<mdbxc::Connection> conn;
    const std::vector<sync::ChangeBatch>& batches;
    std::size_t index;
    bool legacy;

    template<typename T>
    void operator()(const char* name, const std::vector<T>& keys) {
        const auto& batch = batches.at(index++);
        MDBXC_TEST_ASSERT(batch.seq == index && batch.origin_node_id == source_id);
        MDBXC_TEST_ASSERT(batch.ops.size() == keys.size() + 2);
        MDBXC_TEST_ASSERT(batch.ops[0].op_type == sync::ChangeOpType::Put);
        MDBXC_TEST_ASSERT(batch.ops[1].op_type == sync::ChangeOpType::Delete);
        MDBXC_TEST_ASSERT(batch.ops[0].storage_key == batch.ops[1].storage_key);
        MDBXC_TEST_ASSERT(batch.ops[1].storage_key == batch.ops[2].storage_key);
        const auto flags = mdbxc::get_mdbx_flags<T>();
        auto read = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        MDBX_dbi dbi;
        mdbxc::check_mdbx(mdbx_dbi_open(read.handle(), name, MDBX_DB_ACCEDE, &dbi), "open replica");
        unsigned stored = 0;
        mdbxc::check_mdbx(mdbx_dbi_flags(read.handle(), dbi, &stored), "read replica flags");
        MDBXC_TEST_ASSERT(stored == flags);
        MDBX_stat stat{};
        mdbxc::check_mdbx(mdbx_dbi_stat(read.handle(), dbi, &stat, sizeof(stat)), "count replica");
        MDBXC_TEST_ASSERT(stat.ms_entries == keys.size());
        for (std::size_t n = 0; n < batch.ops.size(); ++n) {
            const auto& op = batch.ops[n];
            MDBXC_TEST_ASSERT(op.dbi_name == name && op.dbi_flags == (legacy ? 0u : static_cast<unsigned>(flags)));
            if (n < 2) continue;
            const T key = keys[n - 2];
            mdbxc::SerializeScratch scratch;
            auto raw = mdbxc::serialize_key(key, scratch);
            MDBXC_TEST_ASSERT(op.op_type == sync::ChangeOpType::Put);
            MDBXC_TEST_ASSERT(op.storage_key.size() == raw.iov_len);
            MDBXC_TEST_ASSERT(std::memcmp(op.storage_key.data(), raw.iov_base, raw.iov_len) == 0);
            MDBX_val value;
            mdbxc::check_mdbx(mdbx_get(read.handle(), dbi, &raw, &value), "replica key");
            MDBXC_TEST_ASSERT(mdbxc::deserialize_value<unsigned>(value) == n - 1);
        }
    }
};

sync::PullResponse capture() {
    Capture source{connect("numeric-source.mdbx"), false};
    sync::SyncEngine engine(source.conn);
    engine.initialize_local_identity(source_id, database_id);
    sync::ThreadLocalChangeAccumulator sink(source.conn);
    {
        sync::SyncCaptureScope scope(source.conn, sink);
        numeric_keys::for_each_type(source);
    }
    sync::PullRequest request;
    request.requester = replica_id;
    request.db_id = database_id;
    const auto response = engine.handle_pull(request);
    MDBXC_TEST_ASSERT(response.ok && !response.has_more && !response.batches.empty());
    return response;
}

void replay(sync::PullResponse response, bool legacy) {
    const char* path = legacy ? "numeric-legacy.mdbx" : "numeric-replica.mdbx";
    {
        const auto replica = connect(path);
        sync::SyncEngine engine(replica);
        engine.initialize_local_identity(replica_id, database_id);
        if (legacy) {
            // Missing flags are safe only for explicitly prepared matching
            // DBIs and unchanged physical bytes, not arbitrary old codecs.
            Capture seed{replica, true};
            numeric_keys::for_each_type(seed);
            for (auto& batch : response.batches) {
                for (auto& op : batch.ops) op.dbi_flags = 0;
            }
        }
        sync::PushRequest push;
        push.sender = source_id;
        push.db_id = database_id;
        push.batches = sync::TransportMessageCodec::decode_pull_response(
            sync::TransportMessageCodec::encode_pull_response(response)).batches;
        const auto result = engine.handle_push(push);
        MDBXC_TEST_ASSERT(result.ok);
        MDBXC_TEST_ASSERT(result.receiver_have.last_seq_for(source_id) == push.batches.size());
    }

    Verify verify{connect(path), response.batches, 0, legacy};
    numeric_keys::for_each_type(verify);
    MDBXC_TEST_ASSERT(verify.index == response.batches.size());
    sync::SyncEngine reopened(verify.conn);
    MDBXC_TEST_ASSERT(reopened.applied_cursor().last_seq_for(source_id) == verify.index);
    auto retry = verify.conn->transaction();
    for (const auto& batch : response.batches) {
        MDBXC_TEST_ASSERT(reopened.apply_batch(retry.handle(), batch) == sync::ApplyResult::Skipped);
    }
    retry.commit();
}
} // namespace

int main() {
    try {
        const auto page = capture();
        replay(page, false);
        replay(page, true);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
