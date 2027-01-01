#include "test_assert.hpp"
#include <mdbx_containers/tables.hpp>
#include <mdbx_containers/TableSequence.hpp>
#include <mdbx_containers/vector.hpp>
#if MDBXC_SYNC_ENABLED
#include <mdbx_containers/sync.hpp>
#endif

#include <atomic>
#include <chrono>
#include <fstream>
#include <future>
#include <iterator>
#include <limits>
#include <thread>

namespace {
namespace mx = mdbxc::detail::storage_v1;
using Map = mdbxc::KeyValueTable<std::int32_t, std::uint32_t>;
using Alias = mdbxc::KeyValueTable<std::uint32_t, std::uint32_t>;
using Text = mdbxc::KeyValueTable<std::string, std::string>;
using Conn = std::shared_ptr<mdbxc::Connection>;
using Mode = mdbxc::StorageMode;
using mdbxc::TransactionMode;
static_assert(!std::is_assignable<mdbxc::BaseTable&, const mdbxc::BaseTable&>::value,
              "Cross-wrapper assignment through BaseTable bypasses type admission");
static_assert(std::is_copy_assignable<Map>::value, "Keep same-type map assignment");

template<class Fn>
void denied(Fn fn, int expected = MDBX_INCOMPATIBLE) {
    try { fn(); }
    catch (const mdbxc::MdbxException& error) {
        MDBXC_TEST_ASSERT(error.error_code() == expected);
        return;
    }
    throw std::runtime_error("MXCT check did not refuse the operation");
}

template<class Fn>
void invalid(Fn fn) {
    try { fn(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("Expected an invalid transaction or name");
}

mdbxc::Config config(const char* path) {
    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.storage_mode = Mode::InitializeEmpty;
    cfg.max_dbs = 8;
    return cfg;
}

MDBX_dbi formats(MDBX_txn* txn) {
    MDBX_dbi dbi;
    mdbxc::check_mdbx(mdbx_dbi_open(txn, "_mdbxc_formats", MDBX_DB_DEFAULTS, &dbi), "MXCT");
    return dbi;
}

std::vector<unsigned char> record(MDBX_txn* txn, const std::string& key) {
    const auto dbi = formats(txn);
    auto k = mdbxc::SerializeScratch::view(key.data(), key.size());
    MDBX_val v;
    const int rc = mdbx_get(txn, dbi, &k, &v);
    if (rc == MDBX_NOTFOUND) return {};
    mdbxc::check_mdbx(rc, "Read MXCT test record");
    const auto* p = static_cast<const unsigned char*>(v.iov_base);
    return std::vector<unsigned char>(p, p + v.iov_len);
}

void put(MDBX_txn* txn, const std::string& key, const std::vector<unsigned char>& bytes) {
    auto k = mdbxc::SerializeScratch::view(key.data(), key.size());
    auto v = mdbxc::SerializeScratch::view(bytes.data(), bytes.size());
    mdbxc::check_mdbx(mdbx_put(txn, formats(txn), &k, &v, MDBX_UPSERT), "Inject MXCT failure");
}

void codec() {
    mx::HeaderRecord header;
    denied([&header] { mx::encode_header(header); });
    header.lineage[0] = 2;
    header.last = 0x0102030405060708ULL;
    auto bytes = mx::encode_header(header);
    MDBXC_TEST_ASSERT(bytes.size() == 29 && std::memcmp(bytes.data(), "MXCT\1\2", 6) == 0);
    for (unsigned i = 0; i < 8; ++i) MDBXC_TEST_ASSERT(bytes[21 + i] == i + 1);
    for (unsigned i = 0; i < 29; ++i)
        denied([&bytes, i] { mx::decode_header({bytes.data(), i}); });
    std::vector<unsigned char> unaligned(1, 0);
    unaligned.insert(unaligned.end(), bytes.begin(), bytes.end());
    MDBXC_TEST_ASSERT(mx::decode_header({unaligned.data() + 1, 29}).last == header.last);
    denied([&unaligned] { mx::decode_header({unaligned.data(), 30}); });
    for (int i : {0, 4, 5}) {
        auto bad = bytes;
        bad[i] = 0;
        denied([&bad] { mx::decode_header({bad.data(), bad.size()}); });
    }
    const unsigned char one[] = {0,0,0,0,0,0,0,1, 0,0,0,1, 0};
    for (unsigned n = 0; n <= 13; ++n) {
        if (n != 12) denied([&one, n] { mx::decode_mapping({one, n}, 1); });
    }
    denied([&one] { mx::decode_mapping({one, 12}, 0); });
    MDBXC_TEST_ASSERT(mx::decode_mapping({one, 12}, 1) == 1);
}

void assert_inventory(const Conn& conn, const mdbxc::Transaction& txn, std::uint64_t user_maps) {
    const auto inventory = conn->inspect_checked_inventory(txn);
    MDBXC_TEST_ASSERT(inventory.user_maps == user_maps && inventory.internal_dbis == 1);
    MDBXC_TEST_ASSERT(conn->named_table_count(txn) == user_maps + 1);
    MDBXC_TEST_ASSERT(conn->inspect_environment(txn).catalog_entries == user_maps + 1);
}

void assert_empty(const Conn& conn) {
    auto txn = conn->transaction(TransactionMode::READ_ONLY);
    assert_inventory(conn, txn, 0);
    MDBXC_TEST_ASSERT(record(txn.handle(), "rows").empty());
    const auto header = record(txn.handle(), std::string(1, 0));
    MDBXC_TEST_ASSERT(header.size() == 29 && mx::read_be(header.data() + 21, 8) == 0);
    MDBXC_TEST_ASSERT(!mdbxc::dbi_detail::catalog_contains(txn.handle(), "rows"));
}

void checked_inventory() {
    auto cfg = config("inventory.mdbx");
    cfg.max_dbs = 3;
    cfg.page_size = 4096;
    const auto conn = mdbxc::Connection::create(cfg);
    auto legacy_cfg = config("inventory-legacy.mdbx");
    legacy_cfg.storage_mode = Mode::Unchecked;
    const auto other = mdbxc::Connection::create(legacy_cfg);
    {
        auto legacy = other->transaction(TransactionMode::READ_ONLY);
        denied([&other, &legacy] { other->inspect_checked_inventory(legacy); });
        invalid([&conn, &legacy] { conn->inspect_checked_inventory(legacy); });
    }

    {
        auto pinned = conn->transaction(TransactionMode::READ_ONLY);
        assert_inventory(conn, pinned, 0);
        auto creator = std::async(std::launch::async, [&conn] {
            auto writer = conn->transaction();
            Map::create_only(conn, "rows", writer, {{1, 2}});
            Text::create_only(conn, "empty", writer);
            assert_inventory(conn, writer, 2);
            writer.commit();
        });
        creator.get();
        assert_inventory(conn, pinned, 0);
        pinned.commit();
        invalid([&conn, &pinned] { conn->inspect_checked_inventory(pinned); });
    }
    {
        auto writer = conn->transaction();
        denied([&conn, &writer] { Text::create_only(conn, "overflow", writer); }, MDBX_DBS_FULL);
        invalid([&conn, &writer] { conn->inspect_checked_inventory(writer); });
        writer.rollback();
    }
    {
        auto writer = conn->transaction();
        assert_inventory(conn, writer, 2);
        // Simulate an out-of-band extra MainDB row. No such write is supported.
        MDBX_dbi dbi;
        mdbxc::check_mdbx(mdbx_dbi_open(writer.handle(), nullptr, MDBX_DB_DEFAULTS, &dbi), "MainDB");
        char one = 'x';
        MDBX_val k{&one, 1};
        MDBX_val v{&one, 1};
        mdbxc::check_mdbx(mdbx_put(writer.handle(), dbi, &k, &v, MDBX_NOOVERWRITE), "Inject ordinary row");
        denied([&conn, &writer] { conn->inspect_checked_inventory(writer); });
        writer.rollback();
    }

    conn->disconnect();
    cfg.storage_mode = Mode::Checked;
    cfg.read_only = true;
    cfg.page_size = 0; // Reopen with a different request; inspect the actual file.
    conn->connect(cfg);
    auto reader = conn->transaction(TransactionMode::READ_ONLY);
    assert_inventory(conn, reader, 2);
    const auto env = conn->inspect_environment(reader);
    MDBXC_TEST_ASSERT(env.page_size == 4096 && env.max_dbs == 3);
    MDBXC_TEST_ASSERT(env.max_key_bytes == static_cast<std::size_t>(
        mdbx_env_get_maxkeysize_ex(conn->env_handle(), MDBX_DB_DEFAULTS)));
    MDBXC_TEST_ASSERT(Map::open_existing(conn, "rows", reader).at(1, reader) == 2);
    MDBXC_TEST_ASSERT(Text::open_existing(conn, "empty", reader).empty(reader));
}

void rollback_and_retry() {
    auto cfg = config("retry.mdbx");
    const auto conn = mdbxc::Connection::create(cfg);
    for (int step : {1, 2, 3}) {
        mx::fail_after_catalog_write() = step;
        auto txn = conn->transaction();
        denied([&conn, &txn] { Map::create_only(conn, "rows", txn); }, MDBX_EIO);
        MDBXC_TEST_ASSERT(!txn.is_active_on_this_thread());
        txn.rollback();
        assert_empty(conn);
    }
    {
        auto txn = conn->transaction();
        Map::create_only(conn, "rows", txn, {{1, 2}});
        MDBXC_TEST_ASSERT(record(txn.handle(), "rows").size() == 12);
        assert_inventory(conn, txn, 1);
        txn.rollback();
    }
    assert_empty(conn);
    {
        auto txn = conn->transaction();
        denied([&conn, &txn] {
            Map::create_only(conn, "rows", txn, {{1, 2}, {1, 3}});
        }, MDBX_KEYEXIST);
        MDBXC_TEST_ASSERT(!txn.is_active_on_this_thread());
        txn.rollback();
    }
    assert_empty(conn);
    {
        auto txn = conn->transaction();
        Map::create_only(conn, "rows", txn, {{1, 2}});
        mdbxc::detail::fail_next_transaction_commit_for_test(MDBX_EIO);
        denied([&txn] { txn.commit(); }, MDBX_EIO);
    }
    assert_empty(conn);

    Map rows(conn, "rows");
    rows.insert_or_assign(0, 111);
    auto other = rows;
    other = rows;
    MDBXC_TEST_ASSERT(other.at(0) == 111);
    {
        auto txn = conn->transaction();
        const auto mapping = record(txn.handle(), "rows");
        MDBXC_TEST_ASSERT(mapping.size() == 12 && mapping[7] == 1 && mapping[11] == 1);
        rows.clear(txn);
        MDBXC_TEST_ASSERT(record(txn.handle(), "rows") == mapping);
        rows.insert_or_assign(0, 111, txn);
        Text::create_only(conn, "text", txn, {{"a", "b"}});
        txn.commit();
    }
    denied([&conn] { Alias other(conn, "rows"); });
    denied([&conn] { Map other(conn, std::string("rows\0more", 9)); });
    denied([&conn] { Map other(conn, "rows", MDBX_DB_ACCEDE); });
    denied([&conn] { mdbxc::KeyTable<std::int32_t> set(conn, "rows"); });
    denied([&conn] { mdbxc::AnyValueTable<std::int32_t> any(conn, "rows"); });
    denied([&conn] { mdbxc::ValueTable<std::string> value(conn, "text"); });
    denied([&conn] { mdbxc::MetadataTable meta(conn, "text"); });
    denied([&conn] { mdbxc::SequenceTable<std::string> seq(conn, "rows"); });
    denied([&conn] { mdbxc::HashedKeyValueStore<std::string, std::string> hash(conn, "text"); });
    denied([&conn] { mdbxc::KeyOrderedMultiValueTable<std::string, std::string> sorted(conn, "text"); });
    denied([&conn] { mdbxc::KeyMultiValueTable<std::string, std::string> multi(conn, "text"); });
    denied([&conn] { mdbxc::KeyValueTable<std::string, std::vector<int>> opaque(conn, "text"); });
    denied([&rows] { mdbxc::TableSequence seq(rows); });
    invalid([&conn] { Text reserved(conn, "_mdbxc_formats"); });
#   if MDBXC_SYNC_ENABLED
    denied([&conn] { mdbxc::sync::SyncEngine engine(conn); });
    auto offline = std::make_shared<mdbxc::Connection>();
    mdbxc::sync::SyncEngine early(offline);
    denied([&offline] { offline->connect(config("early.mdbx")); });
    mdbxc::Config raw;
    raw.pathname = "raw.mdbx";
    offline->connect(raw);
    auto writer = conn->transaction();
    invalid([&early, &writer] { early.apply_batch_ex(writer.handle(), mdbxc::sync::ChangeBatch{}); });
    writer.rollback();
    denied([&conn] { mdbxc::sync::ThreadLocalChangeAccumulator direct(conn); });
    mdbxc::sync::ThreadLocalChangeAccumulator sink(offline);
    denied([&conn, &sink] { mdbxc::sync::SyncCaptureScope guard(conn, sink); });
    denied([&rows, &sink] {
        mdbxc::sync::VersionedKeyValueTable<std::int32_t, std::uint32_t> versioned(rows, sink);
    });
    MDBXC_TEST_ASSERT(!conn->sync_capture());
    {
        auto reader = conn->transaction(TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(conn->named_table_count(reader) == 3);
    }
#   endif
    conn->disconnect();
    conn->connect();
    invalid([&rows] { rows.at(0); });
    MDBXC_TEST_ASSERT(Map(conn, "rows").at(0) == 111);
    MDBXC_TEST_ASSERT(Text(conn, "text").at("a") == "b");
    conn->disconnect();
    cfg.storage_mode = Mode::Unchecked;
    denied([&cfg] { mdbxc::Connection::create(cfg); });
    cfg.read_only = true;
    denied([&cfg] { mdbxc::Connection::create(cfg); });
    cfg.storage_mode = Mode::Checked;
    denied([&cfg] { Alias wrong(cfg, "rows"); });
    MDBXC_TEST_ASSERT(Map(cfg, "rows").at(0) == 111);
}

void indirect_access() {
    const auto conn = mdbxc::Connection::create(config("indirect.mdbx"));
    denied([&conn] { mdbxc::VectorStore store(conn, "vec"); });
    mdbxc::VectorCollectionDescriptor desc;
    desc.collection_id = "vec";
    desc.dimension = 3;
    desc.vector_codec_id = "raw-f32";
    desc.vector_codec_version = 1;
    desc.signature_encoder_id = "none";
    desc.signature_encoder_version = 1;
    desc.block_layout_version = 1;
    denied([&conn, &desc] { mdbxc::VectorCollection collection(conn, desc); });
    assert_empty(conn);
#   if MDBXC_SYNC_ENABLED
    using Codec = mdbxc::sync::KeyValueLogicalStringCodec<std::string>;
    using Adapter = mdbxc::sync::KeyValueTableLogicalAdapter<std::string, std::string, Codec, Codec>;
    Text table(conn, "text");
    table.insert_or_assign("x", "original");
    Adapter adapter(table, "logical-v1");
    mdbxc::sync::LogicalTableRegistry registry;
    registry.register_adapter(&adapter);
    denied([&adapter] { (void)adapter.begin_capture_session(); });
    const std::vector<mdbxc::sync::LogicalChange> changes = {
        adapter.make_upsert("x", "direct"), adapter.make_delete("x"), adapter.make_clear()};
    {
        auto txn = conn->transaction();
        for (const auto& change : changes) {
            MDBXC_TEST_ASSERT(!adapter.preflight(txn.handle(), change).ok);
            MDBXC_TEST_ASSERT(!adapter.apply(txn.handle(), change).ok);
        }
        MDBXC_TEST_ASSERT(!registry.preflight_then_apply(txn.handle(), changes).ok);
        denied([&conn, &txn] {
            mdbxc::Connection::SyncCaptureSuppressionScope scope(*conn, txn.handle());
        });
        MDBXC_TEST_ASSERT(table.at("x", txn) == "original" && conn->named_table_count(txn) == 2);
        txn.commit();
    }
    conn->disconnect();
    conn->connect();
    MDBXC_TEST_ASSERT(Text(conn, "text").at("x") == "original");
#   endif
}

void octets_and_singleton() {
    using Bytes = std::vector<std::uint8_t>;
    using Profiles = mdbxc::KeyValueTable<std::string, Bytes>;
    using Singleton = mdbxc::ValueTable<Bytes>;
    using Plain = mdbxc::KeyValueTable<std::uint32_t, Bytes>;
    using Contract = mdbxc::EncodedMapOptions<11, 42, 3>;
    using Encoded = mdbxc::KeyValueTable<Bytes, Bytes, Contract>;
    const Bytes data{0xff, 0, 0x7f};
    const std::string raw(reinterpret_cast<const char*>(data.data()), data.size());
    auto cfg = config("octet-storage.mdbx");
    cfg.max_dbs = 4;
    const auto conn = mdbxc::Connection::create(cfg);
    {
        auto txn = conn->transaction();
        Profiles::create_only(conn, "rows", txn, {{raw, data}});
        Singleton::create_only(conn, "state", txn, data);
        Encoded::create_only(conn, "encoded", txn, {{data, data}});
        assert_inventory(conn, txn, 3);
        txn.rollback();
    }
    assert_empty(conn);
    {
        auto txn = conn->transaction();
        Profiles::create_only(conn, "rows", txn, {{raw, data}, {"empty", {}}});
        Singleton::create_only(conn, "state", txn, data);
        Encoded::create_only(conn, "encoded", txn, {{data, data}});
        txn.commit();
    }
    Singleton singleton(conn, "state");
    MDBXC_TEST_ASSERT(singleton.get() == data);
    denied([&conn] { Plain alias(conn, "state"); });
    denied([&conn] { Singleton alias(conn, "rows"); });
    denied([&conn] { Profiles alias(conn, "encoded"); });
    denied([&conn] { Encoded alias(conn, "rows"); });
    denied([&conn] { mdbxc::ValueTable<std::uint32_t> alias(conn, "state"); });
    using Strings = mdbxc::KeyValueTable<std::string, std::string, Contract>;
    MDBXC_TEST_ASSERT(Strings(conn, "encoded").at(raw) == raw);
    MDBXC_TEST_ASSERT(Text(conn, "rows").at(raw) == raw);
    {
        auto txn = conn->transaction();
        invalid([&conn, &txn] { Singleton::open_existing(conn, "state", txn); });
        singleton.set({}, txn);
        MDBXC_TEST_ASSERT(singleton.has_value(txn) && singleton.get(txn).empty());
        txn.rollback();
    }
    conn->disconnect();
    cfg.storage_mode = Mode::Checked;
    cfg.read_only = true;
    conn->connect(cfg);
    auto txn = conn->transaction(TransactionMode::READ_ONLY);
    auto rows = Profiles::open_existing(conn, "rows", txn);
    auto reopened = Singleton::open_existing(conn, "state", txn);
    auto encoded = Encoded::open_existing(conn, "encoded", txn);
    MDBXC_TEST_ASSERT(rows.at(raw, txn) == data && rows.at("empty", txn).empty());
    MDBXC_TEST_ASSERT(encoded.at(data, txn) == data && reopened.get(txn) == data);
    denied([&conn, &txn] { Plain::open_existing(conn, "state", txn); });
    denied([&conn, &txn] { Singleton::open_existing(conn, "absent", txn); }, MDBX_NOTFOUND);
    invalid([&conn, &txn] { Singleton::create_only(conn, "absent", txn); });
    assert_inventory(conn, txn, 3);
    txn.commit();
    MDBXC_TEST_ASSERT(reopened.get() == data);
}

void reject_unproven_singleton() {
    using Native = mdbxc::ValueTable<std::uint32_t>;
    struct Record { std::uint32_t field; };
    using Custom = mdbxc::ValueTable<Record>;
    static_assert(sizeof(Record) == sizeof(std::uint32_t), "Same-width negative control");
    auto cfg = config("unmarked-singleton.mdbx");
    cfg.storage_mode = Mode::Unchecked;
    {
        const auto old = mdbxc::Connection::create(cfg);
        Native cell(old, "state");
        cell.set(42u);
        auto read = old->transaction(TransactionMode::READ_ONLY);
        denied([&old, &read] { Native::open_existing(old, "state", read); });
        MDBXC_TEST_ASSERT(cell.get(read) == 42u);
    }
    cfg.storage_mode = Mode::Checked;
    for (bool ro : {true, false}) {
        cfg.read_only = ro;
        denied([&cfg] { Native cell(cfg, "state"); });
    }
    cfg.storage_mode = Mode::InitializeEmpty;
    denied([&cfg] { Native cell(cfg, "state"); });
    cfg.storage_mode = Mode::Unchecked;
    MDBXC_TEST_ASSERT(Native(cfg, "state").get() == 42u);

    const auto conn = mdbxc::Connection::create(config("custom-singleton.mdbx"));
    {
        auto writer = conn->transaction();
        Native::create_only(conn, "rows", writer, 42u);
        denied([&conn, &writer] { Custom::create_only(conn, "custom", writer); });
        MDBXC_TEST_ASSERT(!writer.is_active_on_this_thread());
        writer.rollback();
    }
    assert_empty(conn);
    {
        auto writer = conn->transaction();
        Native::create_only(conn, "state", writer, 42u);
        writer.commit();
    }
    denied([&conn] { Custom cell(conn, "state"); });
    auto reader = conn->transaction(TransactionMode::READ_ONLY);
    denied([&conn, &reader] { Custom::open_existing(conn, "state", reader); });
    MDBXC_TEST_ASSERT(Native::open_existing(conn, "state", reader).get(reader) == 42u);
    assert_inventory(conn, reader, 1);
}

void singleton_admission() {
    using Singleton = mdbxc::ValueTable<std::string>;
    auto cfg = config("singleton-schema.mdbx");
    cfg.max_dbs = 3;
    const auto conn = mdbxc::Connection::create(cfg);
    {
        auto txn = conn->transaction();
        Map::create_only(conn, "rows", txn);
        Text::create_only(conn, "other", txn);
        denied([&conn, &txn] { Singleton::create_only(conn, "state", txn); }, MDBX_DBS_FULL);
        MDBXC_TEST_ASSERT(!txn.is_active_on_this_thread());
        bool rejected = false;
        try { txn.commit(); }
        catch (const mdbxc::MdbxException&) { rejected = true; }
        MDBXC_TEST_ASSERT(rejected);
        if (txn.handle()) txn.rollback();
    }
    assert_empty(conn);
    {
        auto txn = conn->transaction();
        Text::create_only(conn, "rows", txn);
        mx::fail_after_catalog_write() = 2;
        denied([&conn, &txn] { Singleton::create_only(conn, "state", txn, "seed"); }, MDBX_EIO);
        MDBXC_TEST_ASSERT(!txn.is_active_on_this_thread());
        txn.rollback();
    }
    assert_empty(conn);
    {
        auto txn = conn->transaction();
        Alias::create_only(conn, "rows", txn, {{0u, 42u}});
        Singleton::create_only(conn, "state", txn);
        txn.commit();
    }
    Singleton state(conn, "state");
    MDBXC_TEST_ASSERT(state.empty());
    state.set("ok");
    denied([&conn] { mdbxc::ValueTable<std::uint32_t> alias(conn, "rows"); });
    {
        auto txn = conn->transaction();
        denied([&conn, &txn] { Singleton::create_only(conn, "state", txn); }, MDBX_KEYEXIST);
        MDBXC_TEST_ASSERT(!txn.is_active_on_this_thread());
        txn.rollback();
    }
    MDBXC_TEST_ASSERT(state.get() == "ok");

    // Contradict a legitimate marker without changing INTEGERKEY or the value codec.
    for (bool extra : {true, false}) {
        auto txn = conn->transaction();
        MDBX_dbi dbi;
        mdbxc::check_mdbx(mdbx_dbi_open(txn.handle(), "state", MDBX_INTEGERKEY, &dbi), "Fixture DBI");
        mdbxc::SerializeScratch sc;
        const auto key = mdbxc::serialize_key<true>(std::uint32_t(1), sc);
        auto val = mdbxc::SerializeScratch::view("extra", 5);
        mdbxc::check_mdbx(mdbx_put(txn.handle(), dbi, &key, &val, MDBX_UPSERT), "Fixture row");
        if (!extra) MDBXC_TEST_ASSERT(state.erase(txn));
        txn.commit();
        denied([&conn] { Singleton bad(conn, "state"); });
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        denied([&conn, &read] { Singleton::open_existing(conn, "state", read); });
    }
}

void application_codec() {
    using Format = mdbxc::EncodedMapOptions<0x1234, 0x5678, 1>;
    using Other = mdbxc::EncodedMapOptions<0x1234, 0x5679, 1>;
    using Next = mdbxc::EncodedMapOptions<0x1234, 0x5678, 2>;
    using Typed = mdbxc::KeyValueTable<std::string, std::string, Format>;
    using AliasId = mdbxc::KeyValueTable<std::string, std::string, Other>;
    using AliasRev = mdbxc::KeyValueTable<std::string, std::string, Next>;
    auto cfg = config("encoded.mdbx");
    const auto conn = mdbxc::Connection::create(cfg);
    const std::string k("k\0x", 3), v("v\0x", 3);
    auto writer = conn->transaction();
    Typed::create_only(conn, "bytes", writer, {{k, v}});
    writer.commit();
    MDBXC_TEST_ASSERT(Typed(conn, "bytes").at(k) == v);
    denied([&conn] { Text plain(conn, "bytes"); });
    denied([&conn] { AliasId alias(conn, "bytes"); });
    denied([&conn] { AliasRev alias(conn, "bytes"); });
    denied([&conn] { mdbxc::KeyValueTable<int, std::string, Format> unsupported(conn, "int"); });
    conn->disconnect();
    cfg.read_only = true;
    cfg.storage_mode = Mode::Checked;
    conn->connect(cfg);
    {
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        denied([&conn, &read] { Text::open_existing(conn, "bytes", read); });
        denied([&conn, &read] { AliasRev::open_existing(conn, "bytes", read); });
        auto table = Typed::open_existing(conn, "bytes", read);
        MDBXC_TEST_ASSERT(table.at(k, read) == v);
    }
    conn->disconnect();
    cfg.read_only = false;
    conn->connect(cfg);
    auto bad = conn->transaction();
    const std::string revision("\0\1\0\0\0\0\0\0\0\1\0\0\0\1", 14);
    auto bytes = record(bad.handle(), revision);
    MDBXC_TEST_ASSERT(bytes.size() == 53 && bytes[32] == 1);
    for (std::size_t n = 0; n < bytes.size(); ++n)
        denied([&bytes, n] { mx::decode_revision({bytes.data(), n}, "bytes"); });
    bytes[32] = 0;
    put(bad.handle(), revision, bytes);
    bad.commit();
    conn->disconnect();
    denied([&conn] { conn->connect(); });
    cfg.storage_mode = Mode::Unchecked;
    cfg.pathname = "no-marker.mdbx";
    denied([&cfg] { Typed unmarked(cfg, "bytes"); });
}

template<class Policy>
using BytesMap = mdbxc::KeyValueTable<std::string, std::string, Policy>;

void qualified_codec() {
    using Format = mdbxc::EncodedMapOptions<11, 22, 1>;
    using Other = mdbxc::EncodedMapOptions<12, 22, 1>;
    using Next = mdbxc::EncodedMapOptions<11, 22, 2>;
    constexpr Format codec{};
    using Qualified = decltype(codec);
    static_assert(std::is_same<Qualified, const Format>::value, "Reproduce constexpr policy");
    const std::string key("k\0x", 3), value("v\0x", 3);
    auto cfg = config("qualified.mdbx");
    const auto conn = mdbxc::Connection::create(cfg);
    {
        auto write = conn->transaction();
        BytesMap<Qualified>::create_only(conn, "rows", write, {{key, value}});
        write.commit();
    }
    BytesMap<volatile Format> ordinary(conn, "ordinary");
    ordinary.insert_or_assign(key, value);
    MDBXC_TEST_ASSERT(BytesMap<Format>(conn, "ordinary").at(key) == value);
    MDBXC_TEST_ASSERT(BytesMap<const volatile Format>(conn, "rows").at(key) == value);
    denied([&conn] { BytesMap<const Other> wrong(conn, "ordinary"); });
    denied([&conn] { BytesMap<volatile Next> wrong(conn, "rows"); });
    denied([&conn] { Text wrong(conn, "ordinary"); });
    denied([&conn] { mdbxc::KeyValueTable<int, std::string, Qualified> wrong(conn, "invalid"); });
    {
        auto write = conn->transaction();
        denied([&conn, &write] {
            mdbxc::KeyValueTable<std::string, int, volatile Format>::create_only(conn, "invalid", write);
        });
        write.rollback();
    }
    // Replace a valid revision within this snapshot after binding a wrapper.
    // Storage must be rechecked before decoding, spending a probe or writing.
    {
        auto write = conn->transaction();
        const std::string second_revision("\0\1\0\0\0\0\0\0\0\2\0\0\0\1", 14);
        auto bytes = record(write.handle(), second_revision);
        const std::size_t codec_offset = 4 + std::string("ordinary").size();
        MDBXC_TEST_ASSERT(bytes.size() == codec_offset + 24 + mx::Descriptor{}.size());
        MDBXC_TEST_ASSERT(mx::read_be(bytes.data() + codec_offset + 4, 8) == 11);
        MDBXC_TEST_ASSERT(mx::read_be(bytes.data() + codec_offset + 12, 8) == 22);
        MDBXC_TEST_ASSERT(mx::read_be(bytes.data() + codec_offset + 20, 4) == 1);
        bytes[codec_offset + 23] = 2;
        put(write.handle(), second_revision, bytes);
        std::string out("sentinel");
        mdbxc::ReadBudget budget(mdbxc::ReadLimits{});
        denied([&ordinary, &key, &out, &budget, &write] { ordinary.find_bounded(key, out, budget, write); });
        MDBXC_TEST_ASSERT(out == "sentinel" && !budget.usage().probes && !budget.usage().decoded_records);
        denied([&ordinary, &key, &write] { ordinary.insert_or_assign(key, "changed", write); });
        write.rollback();
    }
    conn->disconnect();
    cfg.storage_mode = Mode::Checked;
    cfg.read_only = true;
    MDBXC_TEST_ASSERT(BytesMap<Qualified>(cfg, "ordinary").at(key) == value);
    denied([&cfg] { BytesMap<const volatile Next> wrong(cfg, "rows"); });
    conn->connect(cfg);
    {
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(conn->named_table_count(read) == 3);
        MDBXC_TEST_ASSERT(record(read.handle(), "invalid").empty());
        const auto header = record(read.handle(), std::string(1, 0));
        MDBXC_TEST_ASSERT(mx::decode_header({header.data(), header.size()}).last == 2);
        MDBXC_TEST_ASSERT(BytesMap<Format>::open_existing(conn, "rows", read).at(key, read) == value);
        auto map = BytesMap<const volatile Format>::open_existing(conn, "rows", read);
        std::string out;
        mdbxc::ReadBudget budget(mdbxc::ReadLimits{});
        MDBXC_TEST_ASSERT(map.find_bounded(key, out, budget, read) == mdbxc::ReadStatus::Complete);
        MDBXC_TEST_ASSERT(out == value);
        denied([&conn, &read] { BytesMap<const Next>::open_existing(conn, "rows", read); });
        denied([&conn, &read] { BytesMap<const volatile Other>::open_existing(conn, "rows", read); });
        denied([&conn, &read] { Text::open_existing(conn, "rows", read); });
    }
    conn->disconnect();
    cfg.pathname = "qualified-unchecked.mdbx";
    cfg.storage_mode = Mode::Unchecked;
    cfg.read_only = false;
    const auto legacy = mdbxc::Connection::create(cfg);
    denied([&legacy] { BytesMap<Qualified> wrong(legacy, "rows"); });
    denied([&legacy] { BytesMap<volatile Format> wrong(legacy, "rows"); });
    auto write = legacy->transaction();
    denied([&legacy, &write] { BytesMap<const volatile Format>::create_only(legacy, "rows", write); });
    write.rollback();
    auto read = legacy->transaction(TransactionMode::READ_ONLY);
    denied([&legacy, &read] { BytesMap<Qualified>::open_existing(legacy, "rows", read); });
    MDBXC_TEST_ASSERT(!legacy->named_table_count(read) && !mx::Catalog::present(read.handle()));
}

std::string image(const std::string& path) {
    std::ifstream input(path.c_str(), std::ios::binary);
    MDBXC_TEST_ASSERT(input.good());
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void preserve_geometry(bool marked, bool directory) {
    auto cfg = config(marked ? "geometry-checked" : "geometry-plain");
    cfg.pathname += directory ? "-directory" : ".mdbx";
    cfg.no_subdir = !directory;
    cfg.page_size = 4096;
    cfg.growth_step = 1024 * 1024;
    cfg.shrink_threshold = 4 * 1024 * 1024;
    cfg.size_upper = 128 * 1024 * 1024;
    if (!marked) cfg.storage_mode = Mode::Unchecked;
    {
        Map rows(cfg, "rows");
        rows.insert_or_assign(0, 111);
    }
    const auto file = cfg.pathname + (directory ? "/mdbx.dat" : "");
    const auto initial = image(file);
    MDBXC_TEST_ASSERT(!initial.empty());
    // Existing paths select the actual layout, regardless of the creation hint.
    cfg.no_subdir = directory;
    cfg.writemap_mode = directory;
    cfg.size_upper *= 2;
    cfg.growth_step *= 2;
    cfg.storage_mode = marked ? Mode::Unchecked : Mode::Checked;
    denied([&cfg] { mdbxc::Connection::create(cfg); });
    MDBXC_TEST_ASSERT(image(file) == initial);
    cfg.storage_mode = Mode::InitializeEmpty;
    denied([&cfg] { mdbxc::Connection::create(cfg); });
    MDBXC_TEST_ASSERT(image(file) == initial);
    cfg.storage_mode = marked ? Mode::Checked : Mode::Unchecked;
    if (marked) {
        denied([&cfg] { Alias wrong(cfg, "rows"); });
        MDBXC_TEST_ASSERT(image(file) == initial);
    }
    {
        // The ordinary table constructor commits a writer on writable
        // connections, even without CREATE. Isolate the actual reader path.
        const auto conn = mdbxc::Connection::create(cfg);
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        const auto rows = Map::open_existing(conn, "rows", read);
        MDBXC_TEST_ASSERT(rows.at(0, read) == 111);
        const auto info = conn->inspect_environment(read);
        MDBXC_TEST_ASSERT(info.write_map == cfg.writemap_mode);
        MDBXC_TEST_ASSERT(info.upper == static_cast<std::uint64_t>(marked ? cfg.size_upper / 2 : cfg.size_upper));
        read.commit();
    }
    if (marked) MDBXC_TEST_ASSERT(image(file) == initial);
}

void initialize_existing_empty() {
    auto cfg = config("empty-before-init.mdbx");
    cfg.storage_mode = Mode::Unchecked;
    cfg.page_size = 4096;
    cfg.size_upper = 64 * 1024 * 1024;
    mdbxc::Connection::create(cfg)->disconnect();
    cfg.storage_mode = Mode::InitializeEmpty;
    cfg.size_upper *= 2;
    const auto conn = mdbxc::Connection::create(cfg);
    auto read = conn->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(mx::Catalog::present(read.handle()));
    MDBXC_TEST_ASSERT(conn->inspect_environment(read).upper == 64u * 1024 * 1024);
}

void reject_short_files() {
    for (unsigned size : {0u, 1u, 255u, 256u}) {
        auto cfg = config("short");
        cfg.pathname += std::to_string(size) + ".mdbx";
        const std::string original(size, 'q');
        std::ofstream(cfg.pathname.c_str(), std::ios::binary) << original;
        for (auto mode : {Mode::Checked, Mode::InitializeEmpty, Mode::Unchecked}) {
            cfg.storage_mode = mode;
            bool failed = false;
            try { mdbxc::Connection::create(cfg); }
            catch (const mdbxc::MdbxException&) { failed = true; }
            MDBXC_TEST_ASSERT(failed && image(cfg.pathname) == original);
        }
    }
}

void absent_and_capacity() {
    auto legacy = config("legacy.mdbx");
    legacy.storage_mode = Mode::Unchecked;
    {
        Map existing(legacy, "rows");
        existing.insert_or_assign(7, 77);
    }
    legacy.storage_mode = Mode::InitializeEmpty;
    denied([&legacy] { mdbxc::Connection::create(legacy); });
    legacy.storage_mode = Mode::Checked;
    denied([&legacy] { mdbxc::Connection::create(legacy); });
    legacy.read_only = true;
    denied([&legacy] { mdbxc::Connection::create(legacy); });
    legacy.storage_mode = Mode::Unchecked;
    {
        auto conn = mdbxc::Connection::create(legacy);
        MDBXC_TEST_ASSERT(Map(conn, "rows").at(7) == 77);
        auto txn = conn->transaction(TransactionMode::READ_ONLY);
        MDBXC_TEST_ASSERT(!mx::Catalog::present(txn.handle()));
    }
    auto small = config("small.mdbx");
    small.max_dbs = 1;
    auto conn = mdbxc::Connection::create(small);
    denied([&conn] { Map rows(conn, "rows"); }, MDBX_DBS_FULL);
    assert_empty(conn);
    conn->disconnect();
    small.max_dbs = 2;
    small.storage_mode = Mode::Checked;
    conn->connect(small);
    Map rows(conn, "rows");
    rows.insert_or_assign(3, 9);
    MDBXC_TEST_ASSERT(rows.at(3) == 9);
}

void checked_attach() {
    mdbxc::Config cfg;
    cfg.pathname = "not-created.mdbx";
    for (bool read_only : {false, true}) {
        cfg.read_only = read_only;
        bool missing = false;
        try { Map::open_checked_existing(cfg, "rows"); }
        catch (const mdbxc::MdbxException&) { missing = true; }
        MDBXC_TEST_ASSERT(missing && !std::ifstream(cfg.pathname.c_str()).good());
    }
    cfg.read_only = false;
    cfg.storage_mode = Mode::InitializeEmpty;
    invalid([&cfg] { Map::open_checked_existing(cfg, "rows"); });
    MDBXC_TEST_ASSERT(!std::ifstream(cfg.pathname.c_str()).good());
    cfg.storage_mode = Mode::Unchecked;
    cfg.pathname.append("\0other", 6);
    invalid([&cfg] { Map::open_checked_existing(cfg, "rows"); });

    cfg.pathname = "unmarked.mdbx";
    mdbxc::Connection::create(cfg)->disconnect();
    denied([&cfg] { Map::open_checked_existing(cfg, "rows"); });
    {
        // Same flags, same width. An unchecked signed lookup could select the other row.
        Alias raw(cfg, "rows");
        raw.insert_or_assign(0, 111);
        raw.insert_or_assign(0x80000000u, 222);
    }
    for (bool read_only : {true, false}) {
        cfg.read_only = read_only;
        denied([&cfg] { Map::open_checked_existing(cfg, "rows"); });
        denied([&cfg] { Alias::open_checked_existing(cfg, "rows"); });
        Alias raw(cfg, "rows", MDBX_DB_DEFAULTS);
        MDBXC_TEST_ASSERT(raw.at(0) == 111 && raw.at(0x80000000u) == 222);
    }

    cfg = config("attach.mdbx");
    mdbxc::Connection::create(cfg)->disconnect();
    cfg.storage_mode = Mode::Unchecked;
    denied([&cfg] { Map::open_checked_existing(cfg, "rows"); }, MDBX_NOTFOUND);
    cfg.storage_mode = Mode::Checked;
    {
        const auto conn = mdbxc::Connection::create(cfg);
        assert_empty(conn);
        auto write = conn->transaction();
        Map::create_only(conn, "rows", write, {{0, 111}});
        write.commit();
    }
    cfg.storage_mode = Mode::Unchecked;
    for (bool read_only : {true, false}) {
        cfg.read_only = read_only;
        denied([&cfg] { Map::open_checked_existing(cfg, "missing"); }, MDBX_NOTFOUND);
        denied([&cfg] { Alias::open_checked_existing(cfg, "rows"); });
        auto rows = Map::open_checked_existing(cfg, "rows");
        MDBXC_TEST_ASSERT(rows.at(0) == 111 && cfg.storage_mode == Mode::Unchecked);
        const auto conn = rows.connection();
        MDBXC_TEST_ASSERT(conn->checked_storage() && conn->is_read_only() == read_only);
        auto read = conn->transaction(TransactionMode::READ_ONLY);
        // A partial application schema is not an implicit creation request.
        denied([&conn, &read] { Text::open_existing(conn, "missing", read); }, MDBX_NOTFOUND);
        MDBXC_TEST_ASSERT(conn->named_table_count(read) == 2 && record(read.handle(), "missing").empty());
        read.commit();
        if (!read_only) rows.insert_or_assign(1, 222);
    }
    cfg.storage_mode = Mode::Checked;
    {
        auto rows = Map::open_checked_existing(cfg, "rows");
        MDBXC_TEST_ASSERT(rows.at(1) == 222);
        auto write = rows.connection()->transaction();
        put(write.handle(), std::string(1, 0), {0});
        write.commit();
    }
    for (bool read_only : {false, true}) {
        cfg.read_only = read_only;
        denied([&cfg] { Map::open_checked_existing(cfg, "rows"); });
    }
}

void repeated_connect(bool checked) {
    auto cfg = config(checked ? "repeat-checked.mdbx" : "repeat-unchecked.mdbx");
    if (!checked) cfg.storage_mode = Mode::Unchecked;
    const auto conn = mdbxc::Connection::create(cfg);
    Map rows(conn, "rows");
    rows.insert_or_assign(0, 111);
    auto* const env = conn->env_handle();
    const auto effective = checked ? Mode::Checked : Mode::Unchecked;
    cfg.storage_mode = effective;

    conn->connect();
    conn->connect(cfg);
    MDBXC_TEST_ASSERT(conn->env_handle() == env && conn->checked_storage() == checked);
    for (auto mode : {checked ? Mode::Unchecked : Mode::Checked,
                      Mode::InitializeEmpty, static_cast<Mode>(99)}) {
        auto wrong = cfg;
        wrong.storage_mode = mode;
        denied([&conn, &wrong] { conn->connect(wrong); });
        MDBXC_TEST_ASSERT(conn->is_connected() && conn->env_handle() == env);
        MDBXC_TEST_ASSERT(conn->checked_storage() == checked && rows.at(0) == 111);
    }

    // Neither rejection nor a same-mode no-op may replace the saved config.
    auto other = cfg;
    other.read_only = true;
    conn->connect(other);
    MDBXC_TEST_ASSERT(!conn->is_read_only());
    conn->disconnect();
    conn->connect();
    MDBXC_TEST_ASSERT(conn->checked_storage() == checked && !conn->is_read_only());
    invalid([&rows] { rows.at(0); });
    MDBXC_TEST_ASSERT(Map(conn, "rows").at(0) == 111);
    if (checked) denied([&conn] { Alias wrong(conn, "rows"); });

    conn->disconnect();
    conn->connect(other);
    conn->connect(other);
    other.storage_mode = checked ? Mode::Unchecked : Mode::Checked;
    denied([&conn, &other] { conn->connect(other); });
    MDBXC_TEST_ASSERT(conn->is_read_only() && conn->checked_storage() == checked);
    MDBXC_TEST_ASSERT(Map(conn, "rows").at(0) == 111);
    auto reader = conn->transaction(TransactionMode::READ_ONLY);
    MDBXC_TEST_ASSERT(mx::Catalog::present(reader.handle()) == checked);
}

// A lifecycle transition waits for a successful or failed setup, but
// ordinary admission never observes the environment being prepared.
void opening(bool fail) {
    const auto conn = std::make_shared<mdbxc::Connection>();
    conn->configure(config(fail ? "open-error.mdbx" : "open-success.mdbx"));
    std::promise<void> entered, waiting, release;
    auto active = entered.get_future();
    auto close_waits = waiting.get_future();
    auto resume = release.get_future();
    auto start = std::async(std::launch::async, [conn, fail, &entered, &resume] {
        mx::setup_checkpoint() = [&entered, &resume] {
            entered.set_value();
            MDBXC_TEST_ASSERT(resume.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
        };
        if (fail) {
            mx::fail_after_catalog_write() = 1;
            denied([&conn] { conn->connect(); }, MDBX_EIO);
        } else {
            conn->connect();
        }
        mx::setup_checkpoint() = nullptr;
    });
    MDBXC_TEST_ASSERT(active.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    auto stop = std::async(std::launch::async, [conn, fail, &waiting] {
        mx::setup_checkpoint() = [&waiting] { waiting.set_value(); };
        if (fail) conn->disconnect();
        else conn->shutdown();
        mx::setup_checkpoint() = nullptr;
    });
    MDBXC_TEST_ASSERT(close_waits.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    MDBXC_TEST_ASSERT(!conn->is_connected() && !conn->env_handle());
    bool refused = false;
    try { (void)conn->transaction(); }
    catch (const std::logic_error&) { refused = true; }
    MDBXC_TEST_ASSERT(refused && stop.wait_for(std::chrono::seconds(0)) == std::future_status::timeout);
    release.set_value();
    start.get();
    stop.get();
    MDBXC_TEST_ASSERT(!conn->is_connected());
    conn->connect(); // checked reopen after success, fresh retry after rollback
    assert_empty(conn);
}

void contention() {
    auto conn = mdbxc::Connection::create(config("contention.mdbx"));
    auto old = conn->transaction(TransactionMode::READ_ONLY);
    std::promise<void> start;
    auto ready = start.get_future().share();
    auto attempt = [conn, ready](unsigned value) {
        ready.get();
        auto txn = conn->transaction();
        try {
            Map::create_only(conn, "rows", txn, {{1, value}});
            txn.commit();
            return value;
        } catch (const mdbxc::MdbxException& error) {
            MDBXC_TEST_ASSERT(error.error_code() == MDBX_KEYEXIST);
            txn.rollback();
            return 0u;
        }
    };
    auto first = std::async(std::launch::async, attempt, 111u);
    auto second = std::async(std::launch::async, attempt, 222u);
    start.set_value();
    const auto a = first.get(), b = second.get();
    MDBXC_TEST_ASSERT((a == 0) != (b == 0));
    denied([&conn, &old] { Map::open_existing(conn, "rows", old); }, MDBX_NOTFOUND);
    auto newer = std::async(std::launch::async, [conn] {
        return Map(conn, "rows", MDBX_DB_DEFAULTS);
    }).get();
    denied([&newer, &old] { newer.at(1, old); });
    old.commit();
    old.begin();
    MDBXC_TEST_ASSERT(newer.at(1, old) == a + b);
    const auto header = record(old.handle(), std::string(1, 0));
    MDBXC_TEST_ASSERT(header.size() == 29 && mx::read_be(header.data() + 21, 8) == 1);
}

void identity_isolation() {
    auto cfg = config("lineage-a.mdbx");
    auto conn = mdbxc::Connection::create(cfg);
    Map old(conn, "rows");
    old.insert_or_assign(0, 111);
    std::vector<unsigned char> original;
    {
        auto reader = conn->transaction(TransactionMode::READ_ONLY);
        original = record(reader.handle(), std::string(1, 0));
    }
    conn->disconnect();
    conn->connect(config("lineage-b.mdbx"));
    Map replacement(conn, "rows");
    replacement.insert_or_assign(0, 222);
    invalid([&old] { old.erase(0); });
    auto txn = conn->transaction();
    const auto second = record(txn.handle(), std::string(1, 0));
    MDBXC_TEST_ASSERT(second.size() == 29 && second != original);
    // Same name, descriptor, local ID, flags and revision; wrong lineage.
    put(txn.handle(), std::string(1, 0), original);
    denied([&replacement, &txn] { replacement.erase(0, txn); });
    txn.rollback();
    MDBXC_TEST_ASSERT(replacement.at(0) == 222);
    conn->disconnect();
    cfg.storage_mode = Mode::Checked;
    conn->connect(cfg);
    MDBXC_TEST_ASSERT(Map(conn, "rows").at(0) == 111);
    invalid([&replacement] { replacement.at(0); });
}

void orphan_and_unmanaged() {
    auto conn = mdbxc::Connection::create(config("orphan.mdbx"));
    Map rows(conn, "rows");
    rows.insert_or_assign(1, 10);
    {
        MDBX_txn* native = nullptr;
        mdbxc::check_mdbx(mdbx_txn_begin(conn->env_handle(), nullptr, MDBX_TXN_RDONLY, &native),
                          "Test only: unregistered native reader");
        invalid([&rows, native] { rows.at(1, native); });
        mdbxc::check_mdbx(mdbx_txn_abort(native), "Close test reader");
    }
    auto writer = conn->transaction();
    MDBX_dbi dbi;
    mdbxc::check_mdbx(mdbx_dbi_open(writer.handle(), "rows", MDBX_INTEGERKEY, &dbi), "Find fixture");
    // Simulate out-of-band damage. Never reuse the native handle or any
    // wrappers. Managed destructive DDL is not supported in this slice.
    mdbxc::check_mdbx(mdbx_drop(writer.handle(), dbi, true), "Orphan MXCT association");
    writer.commit();
    conn->disconnect();
    denied([&conn] { conn->connect(); });
    MDBXC_TEST_ASSERT(!conn->is_connected());
}

void inconsistent_width() {
    auto conn = mdbxc::Connection::create(config("width.mdbx"));
    Map(conn, "rows").insert_or_assign(42, 42);
    auto txn = conn->transaction();
    const std::string revision("\0\1\0\0\0\0\0\0\0\1\0\0\0\1", 14);
    auto bytes = record(txn.handle(), revision);
    mx::Descriptor wide;
    const bool described = mx::make<std::int64_t, std::uint32_t>(wide);
    MDBXC_TEST_ASSERT(described && bytes.size() == 8 + wide.size());
    std::copy(wide.begin(), wide.end(), bytes.begin() + 8);
    put(txn.handle(), revision, bytes);
    txn.commit();
    conn->disconnect();
    conn->connect();
    using WideMap = mdbxc::KeyValueTable<std::int64_t, std::uint32_t>;
    denied([&conn] { WideMap huge(conn, "rows"); });
    auto reader = conn->transaction(TransactionMode::READ_ONLY);
    denied([&conn, &reader] { WideMap::open_existing(conn, "rows", reader); });
    denied([&conn, &reader] { Map::open_existing(conn, "rows", reader); });
}

void changed_evidence() {
    const auto conn = mdbxc::Connection::create(config("changed.mdbx"));
    Map rows(conn, "rows");
    rows.insert_or_assign(0, 111);
    {
        auto txn = conn->transaction();
        const auto mapping = record(txn.handle(), "rows");
        MDBXC_TEST_ASSERT(mapping.size() == 12);
        MDBXC_TEST_ASSERT(rows.at(0, txn) == 111);
        auto bad = mapping;
        bad[11] = 2;
        put(txn.handle(), "rows", bad);
        bool called = false;
        mdbxc::ReadBudget budget(mdbxc::ReadLimits{});
        denied([&rows, &txn, &budget, &called] {
            rows.with_value_view(0, budget, [&called](mdbxc::MappedBytes) { called = true; }, txn);
        });
        MDBXC_TEST_ASSERT(!called && !budget.usage().probes);
        denied([&rows, &txn] { rows.erase(0, txn.handle()); });
        denied([&rows] { rows.clear(); });
        txn.rollback();
    }

    {
        auto txn = conn->transaction();
        auto header = record(txn.handle(), std::string(1, 0));
        std::fill(header.begin() + 21, header.end(), 0xff);
        put(txn.handle(), std::string(1, 0), header);
        denied([&conn, &txn] { Map::create_only(conn, "overflow", txn); });
        MDBXC_TEST_ASSERT(!txn.is_active_on_this_thread());
        txn.rollback();
    }
    MDBXC_TEST_ASSERT(rows.at(0) == 111);
    {
        auto txn = conn->transaction();
        put(txn.handle(), std::string("\0\2\0\0\0\0\0\0\0\1", 10), {0, 0, 0, 1});
        denied([&rows, &txn] { rows.at(0, txn); });
        txn.commit();
    }
    denied([&rows] { rows.at(0); });
    conn->disconnect();
    denied([&conn] { conn->connect(); });
    MDBXC_TEST_ASSERT(!conn->is_connected());
}
} // namespace

int main() {
    codec();
    checked_inventory();
    indirect_access();
    octets_and_singleton();
    reject_unproven_singleton();
    singleton_admission();
    application_codec();
    qualified_codec();
    rollback_and_retry();
    absent_and_capacity();
    checked_attach();
    repeated_connect(false);
    repeated_connect(true);
    for (bool directory : {false, true}) {
        preserve_geometry(false, directory);
        preserve_geometry(true, directory);
    }
    initialize_existing_empty();
    reject_short_files();
    opening(false);
    opening(true);
    contention();
    identity_isolation();
    orphan_and_unmanaged();
    inconsistent_width();
    changed_evidence();
}
