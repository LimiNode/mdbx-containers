#include <mdbx_containers/tables.hpp>
#include <mdbx_containers/sync.hpp>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace mdbxc;
using Rows = KeyValueTable<std::string, std::string>;
const sync::NodeId origin = {{11}}, replica = {{12}}, database = {{13}};
const std::string key("key\0", 4), value("\0\xff", 2);

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

std::shared_ptr<Connection> connect_db(bool source, bool read_only) {
    Config cfg;
    cfg.pathname = source ? "source.mdbx" : "replica.mdbx";
    cfg.max_dbs = 32;
    cfg.read_only = read_only;
    return Connection::create(cfg);
}

void initialize(bool source) {
    const auto conn = connect_db(source, false);
    sync::SyncEngine engine(conn);
    engine.initialize_local_identity(source ? origin : replica, database);
    Rows rows(conn, "rows"), index(conn, "index");
    sync::ChangeLogStore log(conn->env_handle());
    auto txn = conn->transaction();
    log.open(txn.handle());
    txn.commit();
}

#if defined(MDBXC_CANDIDATE)
MappedBytes view(const std::string& data) {
    return MappedBytes{reinterpret_cast<const unsigned char*>(data.data()), data.size()};
}
#endif

void publish(bool commit) {
    const auto conn = connect_db(true, false);
    sync::ThreadLocalChangeAccumulator sink(conn);
    sync::SyncCaptureScope scope(conn, sink);
#if defined(MDBXC_CANDIDATE)
    TransactionTable rows, index;
    auto txn = conn->transaction();
    require(rows.open(conn, "rows", TableOpenMode::Existing, txn) == TableOpenStatus::Opened &&
            index.open(conn, "index", TableOpenMode::Existing, txn) == TableOpenStatus::Opened, "binding");
    require(rows.insert(view(key), view(value), txn) && index.insert(view(value), view(key), txn), "insert");
#else
    Rows rows(conn, "rows", MDBX_DB_DEFAULTS), index(conn, "index", MDBX_DB_DEFAULTS);
    auto txn = conn->transaction();
    require(rows.insert(key, value, txn) && index.insert(value, key, txn), "insert");
#endif
    // Intentional process termination: no stack unwinding or close/disconnect.
    if (!commit) std::_Exit(81);
    txn.commit();
    std::_Exit(82);
}

sync::ChangeBatch verify(bool source, bool committed) {
    const auto conn = connect_db(source, true);
    Rows rows(conn, "rows"), index(conn, "index");
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    const std::uint64_t count = committed ? 1 : 0;
    require(rows.count(read) == count && index.count(read) == count, "partial data");
    if (committed) require(rows.at(key, read) == value && index.at(value, read) == key, "payload");
    if (!source) {
        sync::SyncEngine engine(conn);
        require(engine.applied_cursor(read.handle()).last_seq_for(origin) == count, "replica progress");
        return sync::ChangeBatch{};
    }
    sync::MetaStore meta(conn->env_handle());
    meta.open(read.handle());
    require(meta.get_local_seq(read.handle()) == count, "source sequence");
    sync::ChangeLogStore log(conn->env_handle());
    log.open(read.handle());
    std::vector<std::uint8_t> bytes;
    require(log.origin_index_matches_changelog(read.handle()), "origin index");
    require(!log.get(read.handle(), origin, count + 1, bytes), "unexpected batch");
    if (!committed) return sync::ChangeBatch{};
    require(log.get(read.handle(), origin, 1, bytes), "missing batch");
    const auto batch = sync::ChangeBatchCodec::decode_exact(bytes);
    require(batch.origin_node_id == origin && batch.seq == 1 && batch.ops.size() == 2, "wrong batch");
    require(sync::ChangeBatchCodec::encode(batch) == bytes, "wire round trip");
    return batch;
}

void specialized(bool write) {
    using Keys = sync::KeyValueLogicalInt32Codec<int>;
    using Values = sync::KeyValueLogicalStringCodec<std::string>;
    using Multi = sync::KeyMultiValueTableLogicalAdapter<int, std::string, Keys, Values>;
    const sync::DbId destination{{14}};
    Config cfg;
    cfg.pathname = "families.mdbx";
    cfg.max_dbs = 32;
    cfg.read_only = !write;
    const auto conn = Connection::create(cfg);
    sync::SyncEngine engine(conn);
    KeyValueTable<int, std::string> rows(conn, "versioned");
    Multi::table_type multi(conn, "duplicates");
    if (write) {
        engine.initialize_local_identity(origin, database);
        Multi adapter(multi, "logical.multi.v3", 3);
        sync::LogicalSchemaRecord schema;
        schema.dbi_name = adapter.primary_dbi();
        schema.dbi_names = adapter.affected_dbis();
        schema.kind = adapter.schema_ref().kind;
        schema.schema_version = adapter.schema_ref().schema_version;
        engine.bind_key_multi_value_logical_capture(adapter, destination, schema);
        multi.insert(1, "same");
        multi.insert(1, "same");
        sync::ThreadLocalChangeAccumulator sink(conn);
        sync::VersionedKeyValueTable<int, std::string> versioned(rows, sink);
        sync::SyncCaptureScope scope(conn, sink);
        versioned.insert_or_assign(1, "retained", {1});
        versioned.insert_or_assign(2, "gone", {2});
        versioned.erase(2, {3});
        return;
    }
    require(multi.count(1, std::string("same")) == 2, "duplicate multiplicity");
    require(engine.logical_journal_known_tail(destination) == 2, "logical journal frontier");
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    require(rows.count(read) == 1 && rows.at(1, read) == "retained" && !rows.contains(2, read),
            "versioned data");
    sync::ChangeLogStore log(conn->env_handle());
    log.open(read.handle());
    std::vector<std::uint8_t> bytes;
    for (std::uint8_t seq = 1; seq <= 3; ++seq) {
        require(log.get(read.handle(), origin, seq, bytes), "missing revision");
        const auto batch = sync::ChangeBatchCodec::decode_exact(bytes);
        require(batch.ops.size() == 1 && batch.ops[0].revision_key == std::vector<std::uint8_t>{seq},
                "revision metadata");
        require(batch.ops[0].op_type == (seq == 3 ? sync::ChangeOpType::Delete : sync::ChangeOpType::Put),
                "revision operation");
        require(sync::ChangeBatchCodec::encode(batch) == bytes, "revision wire round trip");
    }
    require(!log.get(read.handle(), origin, 4, bytes), "unexpected raw journal batch");
}

void apply(const std::string& action) {
    const auto batch = verify(true, true);
    const auto conn = connect_db(false, false);
    sync::SyncEngine engine(conn);
    auto txn = conn->transaction();
    const auto result = engine.apply_batch(txn.handle(), batch);
    require(result == (action == "replay" ? sync::ApplyResult::Skipped : sync::ApplyResult::Applied),
            "apply outcome");
    if (action == "apply-pre") std::_Exit(83);
    txn.commit();
    if (action == "apply-post") std::_Exit(84);
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    try {
        const std::string action(argv[1]);
        if (action == "families-write" || action == "families-read") specialized(action == "families-write");
        else if (action == "initialize") {
            initialize(true);
            initialize(false);
        } else if (action == "publish-pre" || action == "publish-post") publish(action == "publish-post");
        else if (action == "source-empty" || action == "source-full") verify(true, action == "source-full");
        else if (action == "replica-empty" || action == "replica-full") verify(false, action == "replica-full");
        else if (action == "apply-pre" || action == "apply-post" || action == "replay") apply(action);
        else return 2;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << argv[1] << ": " << e.what() << '\n';
        return 1;
    }
}
