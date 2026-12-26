// Out-of-tree fixture only. Compile this TU separately with each revision.
// The v1.0.1 tag has no sync subsystem. Never pass application files here.
#include "../test_assert.hpp"
#include "../support/numeric_keys.hpp"
#include <mdbx_containers.hpp>
#if !defined(NUMERIC_TAG)
#include <mdbx_containers/sync.hpp>
#endif

#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>

namespace {
using Bytes = std::vector<std::uint8_t>;
using Conn = std::shared_ptr<mdbxc::Connection>;

Conn connect(const std::string& path, bool read_only = false) {
    mdbxc::Config config;
    config.pathname = path;
    config.page_size = 4096;
    config.max_dbs = 64;
    config.no_subdir = true;
    config.read_only = read_only;
    return mdbxc::Connection::create(config);
}

struct Write {
    Conn conn;

    template<typename T>
    void operator()(const char* name, const std::vector<T>& keys) {
        mdbxc::KeyValueTable<T, std::uint32_t> rows(conn, name);
        auto txn = conn->transaction();
        for (std::size_t i = 0; i < keys.size(); ++i) {
            MDBXC_TEST_ASSERT(rows.insert(keys[i], static_cast<std::uint32_t>(i + 1), txn));
        }
        txn.commit();
    }
};

std::string hex(const MDBX_val& key) {
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    const auto* data = static_cast<const std::uint8_t*>(key.iov_base);
    for (std::size_t i = 0; i < key.iov_len; ++i) {
        out << std::setw(2) << static_cast<unsigned>(data[i]);
    }
    return out.str();
}

// Enumerate real rows, including their comparator order, not known-key at().
struct Inventory {
    MDBX_txn* txn;
    std::ofstream& file;
    std::string issues;
    bool check_domain;

#if defined(NUMERIC_CURRENT)
    template<typename T>
    void round_trip(const char* name, const MDBX_val& key) {
        try {
            const T value = mdbxc::deserialize_key<T>(key);
            mdbxc::SerializeScratch scratch;
            const auto back = mdbxc::serialize_key(value, scratch);
            if (hex(back) != hex(key)) {
                issues += std::string(name) + ":changed,";
                std::cout << name << " non-roundtrippable key " << hex(key) << " -> " << hex(back) << '\n';
            }
        } catch (const std::runtime_error& error) {
            const std::string message(error.what());
            if (message != "deserialize_key: code unit value out of range" &&
                message != "deserialize_key: integer value out of range") throw;
            issues += std::string(name) + ":rejected,";
            std::cout << name << " out-of-domain key " << hex(key) << '\n';
        }
    }
#endif

    template<typename T>
    void operator()(const char* name, const std::vector<T>& keys) {
        MDBX_dbi dbi;
        mdbxc::check_mdbx(mdbx_dbi_open(txn, name, MDBX_DB_ACCEDE, &dbi), "inventory open");
        unsigned flags;
        mdbxc::check_mdbx(mdbx_dbi_flags(txn, dbi, &flags), "inventory flags");
        MDBX_cursor* raw = nullptr;
        mdbxc::check_mdbx(mdbx_cursor_open(txn, dbi, &raw), "inventory cursor");
        std::unique_ptr<MDBX_cursor, decltype(&mdbx_cursor_close)> cursor(raw, mdbx_cursor_close);
        MDBX_val key, value;
        std::vector<bool> seen(keys.size(), false);
        int rc = mdbx_cursor_get(raw, &key, &value, MDBX_FIRST);
        while (rc == MDBX_SUCCESS) {
            const auto marker = mdbxc::deserialize_value<std::uint32_t>(value);
            MDBXC_TEST_ASSERT(marker && marker <= keys.size() && !seen[marker - 1]);
            seen[marker - 1] = true;
            file << name << ' ' << flags << ' ' << key.iov_len << ' ' << marker << ' ' << hex(key) << '\n';
#if defined(NUMERIC_CURRENT)
            if (check_domain) round_trip<T>(name, key);
#endif
            rc = mdbx_cursor_get(raw, &key, &value, MDBX_NEXT);
        }
        MDBXC_TEST_ASSERT(rc == MDBX_NOTFOUND);
        for (bool found : seen) MDBXC_TEST_ASSERT(found);
    }
};

void inspect(const std::string& path, const std::string& output, const std::string& expected) {
    auto conn = connect(path, true);
    auto txn = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
    std::ofstream file(output.c_str());
    Inventory inventory{txn.handle(), file, "", path == "current-to-current.mdbx"};
    numeric_keys::for_each_type(inventory);
    file.close();
    MDBXC_TEST_ASSERT(file.good());
    if (!inventory.issues.empty()) inventory.issues.pop_back();
    MDBXC_TEST_ASSERT(inventory.issues == expected);
}

#if !defined(NUMERIC_TAG)
namespace sync = mdbxc::sync;
const sync::NodeId origin = {{1}}, database = {{2}}, replica = {{3}};

Bytes read_bytes(const std::string& path) {
    std::ifstream in(path.c_str(), std::ios::binary);
    MDBXC_TEST_ASSERT(in.good());
    return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void write_bytes(const std::string& path, const Bytes& data) {
    std::ofstream file(path.c_str(), std::ios::binary);
    file.write(reinterpret_cast<const char*>(data.data()), data.size());
    file.close();
    MDBXC_TEST_ASSERT(file.good());
}

void capture(const std::string& stem) {
    Write writer{connect(stem + ".mdbx")};
    sync::SyncEngine engine(writer.conn);
    engine.initialize_local_identity(origin, database);
    sync::ThreadLocalChangeAccumulator sink(writer.conn);
    {
        sync::SyncCaptureScope scope(writer.conn, sink);
        numeric_keys::for_each_type(writer);
    }
    sync::PullRequest request;
    request.requester = replica;
    request.db_id = database;
    const auto response = engine.handle_pull(request);
    MDBXC_TEST_ASSERT(response.ok && !response.has_more && !response.batches.empty());
    write_bytes(stem + ".wire", sync::TransportMessageCodec::encode_pull_response(response));
    std::size_t seq = 0;
    for (const auto& batch : response.batches) {
        MDBXC_TEST_ASSERT(batch.seq == ++seq && batch.origin_node_id == origin);
        write_bytes(stem + "." + std::to_string(seq), sync::ChangeBatchCodec::encode(batch));
    }
    std::cout << stem << " batches=" << seq << " wire=" << sync::TransportMessageCodec::codec_version() << '\n';
}

struct ReadBatch {
    sync::PushRequest& push;
    const std::string& sender;

    template<typename T>
    void operator()(const char* name, const std::vector<T>& keys) {
        const auto seq = push.batches.size() + 1;
        const auto data = read_bytes(sender + "." + std::to_string(seq));
        const auto batch = sync::ChangeBatchCodec::decode_exact(data);
        MDBXC_TEST_ASSERT(sync::ChangeBatchCodec::encode(batch) == data);
        MDBXC_TEST_ASSERT(batch.seq == seq && batch.origin_node_id == origin);
        MDBXC_TEST_ASSERT(batch.ops.size() == keys.size());
        for (const auto& op : batch.ops) MDBXC_TEST_ASSERT(op.dbi_name == name);
        push.batches.push_back(batch);
    }
};

void replay(const std::string& sender, const std::string& stem) {
    auto conn = connect(stem + ".mdbx");
    sync::SyncEngine engine(conn);
    engine.initialize_local_identity(replica, database);
    sync::PushRequest push;
    push.db_id = database;
    push.sender = origin;
    ReadBatch reader{push, sender};
    numeric_keys::for_each_type(reader);
    const auto wire = read_bytes(sender + ".wire");
    const bool same_version = (sender == "old") == (sync::TransportMessageCodec::codec_version() == 2);
    bool rejected = false;
    try {
        const auto response = sync::TransportMessageCodec::decode_pull_response(wire);
        MDBXC_TEST_ASSERT(response.ok && response.batches.size() == push.batches.size());
    } catch (const std::runtime_error& error) {
        if (std::string(error.what()) != "Unsupported transport codec_version") throw;
        rejected = true;
    }
    MDBXC_TEST_ASSERT(rejected != same_version);
    MDBXC_TEST_ASSERT(engine.applied_cursor().last_seq_for(origin) == 0);
    // Independent batch-level experiment. No incompatible envelope is forwarded.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const auto result = engine.handle_push(push);
        MDBXC_TEST_ASSERT(result.ok);
        MDBXC_TEST_ASSERT(result.receiver_have.last_seq_for(origin) == push.batches.size());
    }
    std::cout << stem << " transport_rejected=" << rejected << " applied=" << push.batches.size() << '\n';
}
#endif

#if defined(NUMERIC_TAG)
template<class T>
void zero_cases(Conn conn, const std::string& name) {
    mdbxc::KeyValueTable<T, unsigned> both(conn, name);
    MDBXC_TEST_ASSERT(both.insert(-T(0), 1) && both.insert(T(0), 2));
    mdbxc::KeyValueTable<T, unsigned> minus(conn, name + "-minus");
    MDBXC_TEST_ASSERT(minus.insert(-T(0), 1));
}
#elif defined(NUMERIC_CURRENT)
template<class T>
void zero_cases(Conn conn, const std::string& name) {
    mdbxc::KeyValueTable<T, unsigned> both(conn, name, MDBX_DB_DEFAULTS);
    MDBXC_TEST_ASSERT(both.count() == 2 && both.at(-T(0)) == 2 && both.at(T(0)) == 2);
    mdbxc::KeyValueTable<T, unsigned> minus(conn, name + "-minus", MDBX_DB_DEFAULTS);
    MDBXC_TEST_ASSERT(minus.count() == 1 && !minus.contains(T(0)) && !minus.contains(-T(0)));
}

template<class T>
void signed_cases(Conn conn, const char* name) {
    mdbxc::KeyValueTable<T, unsigned> rows(conn, name, MDBX_DB_DEFAULTS);
    // Characterize the unchecked v1 open, not a promise of future compatibility.
    MDBXC_TEST_ASSERT(rows.at(0) == 1 && rows.at((std::numeric_limits<T>::min)()) == 3);
}

void same_flags(Conn conn) {
    signed_cases<std::int32_t>(conn, "i32");
    signed_cases<std::int64_t>(conn, "i64");
    mdbxc::KeyValueTable<char, unsigned> chars(conn, "char", MDBX_DB_DEFAULTS);
    const auto high = static_cast<char>(0x80);
    if (std::numeric_limits<char>::is_signed) {
        MDBXC_TEST_ASSERT(!chars.contains(high));
    } else {
        MDBXC_TEST_ASSERT(chars.at(high) == 3);
    }
#if defined(__SIZEOF_INT128__)
    mdbxc::KeyValueTable<__int128, unsigned> wide(conn, "i128", MDBX_DB_DEFAULTS);
    MDBXC_TEST_ASSERT(wide.at((std::numeric_limits<__int128>::min)()) == 3);
    mdbxc::KeyValueTable<unsigned __int128, unsigned> bytes(conn, "u128", MDBX_DB_DEFAULTS);
    const std::uint16_t one = 1;
    if (*reinterpret_cast<const unsigned char*>(&one) == 1) {
        MDBXC_TEST_ASSERT(bytes.at(static_cast<unsigned __int128>(1) << 120) == 2);
    } else {
        MDBXC_TEST_ASSERT(bytes.at(1) == 2);
    }
#endif
}
#endif
} // namespace

int main(int argc, char** argv) {
    try {
        MDBXC_TEST_ASSERT(argc >= 3);
        const std::string action = argv[1], stem = argv[2];
        if (action == "inspect") {
            inspect(stem + ".mdbx", stem + ".txt", argc == 4 ? argv[3] : "");
#if defined(NUMERIC_TAG)
        } else if (action == "seed") {
            Write writer{connect(stem + ".mdbx")};
            numeric_keys::for_each_type(writer);
            zero_cases<float>(writer.conn, "f32-zero");
            zero_cases<double>(writer.conn, "f64-zero");
#else
        } else if (action == "capture") {
            capture(stem);
        } else if (action == "replay" && argc == 4) {
            replay(stem, argv[3]);
#endif
#if defined(NUMERIC_CURRENT)
        } else if (action == "drift") {
            const auto conn = connect(stem + ".mdbx", true);
            same_flags(conn);
            if (stem == "tag") {
                zero_cases<float>(conn, "f32-zero");
                zero_cases<double>(conn, "f64-zero");
            }
#endif
        } else {
            throw std::invalid_argument("invalid fixture action");
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
