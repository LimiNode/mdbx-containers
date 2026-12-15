#include <mdbx_containers/tables.hpp>
#include <mdbx_containers/vector.hpp>

#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

#if defined(MDBXC_CANDIDATE)
mdbxc::MappedBytes view(const std::string& value) {
    return mdbxc::MappedBytes{reinterpret_cast<const unsigned char*>(value.data()), value.size()};
}
#endif

void exercise(const std::string& path, bool write) {
    using namespace mdbxc;
    Config config;
    config.pathname = path;
    config.max_dbs = 48;
    config.no_subdir = true;
    config.read_only = !write;
#if defined(MDBXC_CANDIDATE)
    config.track_table_bindings = true;
#endif
    const auto connection = Connection::create(config);
    const auto frontier = [&connection]() {
        const auto txn = connection->transaction(TransactionMode::READ_ONLY);
        return mdbx_txn_id(txn.handle());
    };
    const auto initial = frontier();
    KeyValueTable<std::string, std::string> bytes(connection, "bytes");
    KeyValueTable<std::int64_t, std::uint64_t> integer(connection, "integer");
    using Compound = CompositeKey<std::int64_t, std::string, std::uint32_t>;
    KeyValueTable<Compound, std::string> composite(connection, "composite");
    KeyTable<std::string> keys(connection, "keys");
    ValueTable<int> value(connection, "singleton");
    SequenceTable<std::string> seq(connection, "sequence");
    TableSequence allocator(integer);
    MetadataTable meta(connection, "metadata");
    KeyMultiValueTable<int, std::string> multi(connection, "multi");
    KeyOrderedMultiValueTable<int, std::string> ordered(connection, "ordered");
    AnyValueTable<std::string> typed(connection, "typed");
    typed.set_type_tag_check(true);
    HashedKeyValueStore<std::string, std::string> hashed(connection, "hashed");
    HashedKeyValueStore<std::string, int, XXH3Hasher, HashedStoreLayout::SmallValues> small(connection, "small");
    VectorStore vectors(connection, "vectors");
    VectorCollectionDescriptor desc;
    desc.collection_id = "collection";
    desc.dimension = 3;
    desc.metric = VectorMetric::COSINE;
    desc.normalization = VectorNormalization::None;
    desc.vector_codec_id = "raw-f32";
    desc.vector_codec_version = 1;
    desc.signature_encoder_id = "none";
    desc.signature_encoder_version = 1;
    desc.block_layout_version = 1;
    std::unique_ptr<VectorCollection> collection;
    if (write) collection.reset(new VectorCollection(connection, desc));
    const std::string key("key\0x", 5), binary("\0\xff", 2);
    const Compound tuple(-1, key, 42);
    Embedding embedding;
    embedding.dim = 3;
    embedding.values = {1, 0, 0};
    if (write) {
#if defined(MDBXC_CANDIDATE)
        {
            auto txn = connection->transaction();
            TransactionTable table;
            require(table.open(connection, "bytes", TableOpenMode::Existing, txn) == TableOpenStatus::Opened,
                    "strict bytes binding");
            require(table.insert(view(key), view(binary), txn), "strict bytes write");
            txn.commit();
        }
#else
        require(bytes.insert(key, binary), "bytes write");
#endif
        require(integer.insert(-42, 0x11335577), "integer write");
        require(composite.insert(tuple, binary), "composite write");
        require(keys.insert(key), "KeyTable write");
        value.set(-7);
        require(seq.append("first") == 0 && seq.append(binary) == 1, "SequenceTable write");
        auto txn = connection->transaction();
        require(allocator.reserve(4, txn) == 1, "TableSequence write");
        txn.commit();
        meta.set_uint64("count", 42);
        meta.set_string("bytes", binary);
        multi.insert(-10, "dup");
        multi.insert(-10, "dup");
        multi.insert(-10, "other");
        ordered.append(-20, "later");
        ordered.append(-20, "earlier");
        typed.set<int>("number", -100);
        require(hashed.insert(key, std::string(8192, 'x')), "hashed write");
        require(small.insert(key, 17), "small write");
        vectors.add(embedding, "representative", "{}");
        collection->insert_or_assign(key, embedding);
    }
    require(bytes.at(key) == binary && bytes.count() == 1, "bytes read");
    require(integer.at(-42) == 0x11335577, "integer read");
    require(composite.at(tuple) == binary, "composite read");
    require(keys.contains(key) && keys.count() == 1, "KeyTable read");
    require(value.get() == -7, "ValueTable read");
    require(seq.at(0) == "first" && seq.at(1) == binary, "SequenceTable read");
    {
        auto txn = connection->transaction(TransactionMode::READ_ONLY);
        require(allocator.current(txn) == 4, "TableSequence read");
#if defined(MDBXC_CANDIDATE)
        TransactionTable query;
        require(query.open(connection, "physical", TableOpenMode::Existing, txn) == TableOpenStatus::NotFound,
                "strict missing");
        require(query.open(connection, "bytes", TableOpenMode::Existing, txn) == TableOpenStatus::Opened,
                "strict bytes binding");
        ReadBudget budget(ReadLimits{});
        require(query.with_value_view(view(key), budget, [&binary](MappedBytes value) {
            require(std::string(reinterpret_cast<const char*>(value.data), value.size) == binary,
                    "strict bytes payload");
            return true;
        }, txn) == ReadStatus::Complete, "strict bytes read");
#endif
    }
    require(meta.get_uint64("count") == 42 && meta.get_string("bytes") == binary, "MetadataTable read");
    require(multi.count(-10, std::string("dup")) == 2 && multi.count(-10) == 3, "KeyMultiValueTable read");
    require(ordered.find(-20) == std::vector<std::string>{"later", "earlier"}, "KeyOrderedMultiValueTable read");
    require(typed.get<int>("number") == -100, "AnyValueTable read");
    require(hashed.at(key) == std::string(8192, 'x'), "hashed read");
    require(small.at(key) == 17, "small read");
    const auto results = vectors.search(embedding, 1);
    require(results.size() == 1 && results[0].text == "representative" && results[0].metadata_json == "{}",
            "VectorStore read");
    Embedding restored;
    // The historical VectorCollection attempts insertion even in read-only
    // mode. Verify the previous public physical readers independently.
    ValueTable<VectorCollectionDescriptor> stored(connection, "vector_collection_collection_descriptor");
    KeyValueTable<std::string, Embedding> records(connection, "vector_collection_collection_records");
    require(stored.get() == desc && records.count() == 1 && records.at(key).values == embedding.values,
            "VectorCollection physical read");
#if defined(MDBXC_CANDIDATE)
    if (!write) collection.reset(new VectorCollection(connection, desc));
#endif
    if (collection) {
        require(collection->count() == 1 && collection->try_get(key, restored) && restored.values == embedding.values,
                "VectorCollection read");
    }
    if (!write) require(frontier() == initial, "reopen changed the committed frontier");
}

void reopen_legacy_collection(const std::string& path) {
    mdbxc::Config config;
    config.pathname = path;
    config.max_dbs = 48;
    const auto connection = mdbxc::Connection::create(config);
    mdbxc::ValueTable<mdbxc::VectorCollectionDescriptor> stored(
        connection, "vector_collection_collection_descriptor", MDBX_DB_DEFAULTS);
    mdbxc::VectorCollection collection(connection, stored.get());
    mdbxc::Embedding restored;
    require(collection.count() == 1 && collection.try_get(std::string("key\0x", 5), restored) &&
            restored.values == std::vector<float>{1, 0, 0}, "legacy VectorCollection reopen");
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 3) return 2;
    try {
        const std::string action(argv[1]);
        if (action == "legacy") reopen_legacy_collection(argv[2]);
        else if (action == "write" || action == "read") exercise(argv[2], action == "write");
        else return 2;
        std::cout << "PASS " << argv[1] << " " << argv[2] << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
