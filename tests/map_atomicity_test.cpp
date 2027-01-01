#include "test_assert.hpp"
#include <mdbx.h>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

namespace probe {

// This translation unit suspends only the reader that actually missed.
// The key, cursor, native result and transaction are never substituted.
struct Gate {
    std::promise<void> missed;
    std::promise<void> inserted;
};
thread_local Gate* gate = nullptr;
const auto timeout = std::chrono::seconds(10);

void after_miss(const MDBX_txn* txn) {
    if (!gate) return;
    MDBXC_TEST_ASSERT(mdbx_txn_flags(txn) & MDBX_TXN_RDONLY);
    auto inserted = gate->inserted.get_future();
    gate->missed.set_value();
    gate = nullptr;
    MDBXC_TEST_ASSERT(inserted.wait_for(timeout) == std::future_status::ready);
}

int get(const MDBX_txn* txn, MDBX_dbi dbi, const MDBX_val* key, MDBX_val* value) {
    const int rc = mdbx_get(txn, dbi, key, value);
    if (gate && rc == MDBX_NOTFOUND && key->iov_len == 4 && !std::memcmp(key->iov_base, "tick", 4))
        after_miss(txn);
    return rc;
}

int seek(MDBX_cursor* cursor, MDBX_val* key, MDBX_val* value, MDBX_cursor_op op) {
    const int rc = mdbx_cursor_get(cursor, key, value, op);
    if (gate && rc == MDBX_NOTFOUND && op == MDBX_SET_KEY && key->iov_len == sizeof(std::uint64_t))
        after_miss(mdbx_cursor_txn(cursor));
    return rc;
}

} // namespace probe

#define mdbx_get probe::get
#define mdbx_cursor_get probe::seek
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/HashedKeyValueStore.hpp>
#undef mdbx_cursor_get
#undef mdbx_get
#if MDBXC_SYNC_ENABLED
#include <mdbx_containers/sync/capture.hpp>
#endif

namespace {

using namespace mdbxc;
using Rows = KeyValueTable<std::string, std::string>;
struct SameBucket {
    std::uint64_t operator()(ByteView) const noexcept { return 42; }
};
using Large = HashedKeyValueStore<std::string, std::string, SameBucket>;
using Small = HashedKeyValueStore<std::string, std::string, SameBucket, HashedStoreLayout::SmallValues>;

template<class Error, class Fn>
void rejected(Fn fn) {
    bool refused = false;
    try { fn(); } catch (const Error&) { refused = true; }
    MDBXC_TEST_ASSERT(refused);
}

template<class Table>
void proxy_on_reader(Table& table) {
    const std::string existing = table["tick"];
    MDBXC_TEST_ASSERT(existing == "winner");
    rejected<MdbxException>([&table] {
        const std::string absent = table["absent"];
        (void)absent;
    });
    MDBXC_TEST_ASSERT(!table.contains("absent"));
}

#if MDBXC_SYNC_ENABLED
const sync::NodeId origin = {{1}};

void init_capture(const std::shared_ptr<Connection>& conn) {
    auto txn = conn->transaction();
    sync::MetaStore meta(conn->env_handle());
    meta.open(txn.handle());
    meta.set_node_id(txn.handle(), origin);
    sync::ChangeLogStore log(conn->env_handle());
    log.open(txn.handle());
    txn.commit();
}

void check_capture(const std::shared_ptr<Connection>& conn, bool supported) {
    auto txn = conn->transaction(TransactionMode::READ_ONLY);
    sync::ChangeLogStore log(conn->env_handle());
    log.open(txn.handle());
    // Only the ordinary map emits raw puts. Lost races, hits and rollback never do.
    const std::string keys[] = {"tick", "created", "created"};
    const std::string values[] = {"winner", "", "assigned"};
    std::uint64_t seq = 1;
    if (supported) {
        for (unsigned i = 0; i != 3; ++i) {
            std::vector<std::uint8_t> batch;
            MDBXC_TEST_ASSERT(log.get(txn.handle(), origin, seq++, batch));
            auto decoded = sync::ChangeBatchCodec::decode_exact(batch);
            MDBXC_TEST_ASSERT(decoded.ops.size() == 1);
            const auto& op = decoded.ops.front();
            MDBXC_TEST_ASSERT(op.op_type == sync::ChangeOpType::Put && op.dbi_name == "rows");
            MDBXC_TEST_ASSERT(std::string(op.storage_key.begin(), op.storage_key.end()) == keys[i]);
            MDBXC_TEST_ASSERT(std::string(op.value.begin(), op.value.end()) == values[i]);
        }
    }
    MDBXC_TEST_ASSERT(!log.contains(txn.handle(), origin, seq));
    txn.commit();
}
#endif

template<class Table>
void proxy(const std::string& path, bool checked = false) {
    Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 32;
    cfg.page_size = 4096;
    if (checked) cfg.storage_mode = StorageMode::InitializeEmpty;
    {
        const auto conn = Connection::create(cfg);
        Table first(conn, "rows"), second(conn, "rows");
#if MDBXC_SYNC_ENABLED
        std::unique_ptr<sync::ThreadLocalChangeAccumulator> sink;
        std::unique_ptr<sync::SyncCaptureScope> capture;
        if (!checked) {
            init_capture(conn);
            sink.reset(new sync::ThreadLocalChangeAccumulator(conn));
            capture.reset(new sync::SyncCaptureScope(conn, *sink));
        }
#endif
        probe::Gate gate;
        auto missed = gate.missed.get_future();
        auto reader = std::async(std::launch::async, [&first, &gate]() -> std::string {
            probe::gate = &gate;
            return first["tick"];
        });
        MDBXC_TEST_ASSERT(missed.wait_for(probe::timeout) == std::future_status::ready);
        MDBXC_TEST_ASSERT(second.insert("tick", "winner") && second.at("tick") == "winner");
        gate.inserted.set_value();
        MDBXC_TEST_ASSERT(reader.get() == "winner" && second.at("tick") == "winner");

        const std::string created = first["created"];
        MDBXC_TEST_ASSERT(created.empty() && first.at("created").empty());
        first["created"] = std::string("assigned");
        {
            auto txn = conn->transaction();
            const std::string missing = first["pending"];
            MDBXC_TEST_ASSERT(missing.empty() && first.contains("pending", txn));
            first["created"] = std::string("pending");
            const std::string pending = first["created"];
            MDBXC_TEST_ASSERT(pending == "pending");
            txn.rollback();
        }
        auto txn = conn->transaction(TransactionMode::READ_ONLY);
        proxy_on_reader(first);
        MDBXC_TEST_ASSERT(first.count(txn) == 2 && first.at("created", txn) == "assigned");
        txn.commit();
    }
    if (checked) cfg.storage_mode = StorageMode::Checked;
    cfg.read_only = true;
    const auto conn = Connection::create(cfg);
    Table reopened(conn, "rows");
    proxy_on_reader(reopened);
    MDBXC_TEST_ASSERT(reopened.count() == 2 && reopened.at("created") == "assigned");
#if MDBXC_SYNC_ENABLED
    if (!checked) check_capture(conn, std::is_same<Table, Rows>::value);
#endif
}

} // namespace

int main() {
    proxy<Rows>("plain.mdbx");
    proxy<Rows>("checked.mdbx", true);
    proxy<Large>("large.mdbx");
    proxy<Small>("small.mdbx");
}
