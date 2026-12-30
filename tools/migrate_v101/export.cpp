// Build only against mdbx-containers v1.0.1 and its own native libmdbx.
#include <mdbx_containers.hpp>
#include "transfer.hpp"
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <memory>

namespace {
using migration::Claim;
using migration::require;
using mdbxc::check_mdbx;

// v1.0.1 writes int32_t and int64_t keys as object bytes, not signed ranks.
template<class Key>
Key decode(const MDBX_val& raw) {
    require(raw.iov_len == sizeof(Key), "wrong integer key width");
    Key key;
    std::memcpy(&key, raw.iov_base, sizeof(key));
    return key;
}

template<>
std::int16_t decode(const MDBX_val& raw) {
    // The historical small signed key was widened and sign-extended to four bytes.
    const auto wide = decode<std::int32_t>(raw);
    require(wide >= INT16_MIN && wide <= INT16_MAX, "out-of-domain i16 key");
    return static_cast<std::int16_t>(wide);
}

template<>
double decode(const MDBX_val& raw) {
    require(raw.iov_len == sizeof(double), "wrong floating key width");
    const double key = mdbx_double_from_key(raw);
    require(std::isfinite(key), "non-finite floating key");
    return key; // Preserve both zeros here. Only the new codec decides equality.
}

MDBX_dbi inspect(MDBX_txn* txn, const char* name, unsigned expected_flags, std::size_t count) {
    MDBX_dbi dbi;
    check_mdbx(mdbx_dbi_open(txn, name, MDBX_DB_ACCEDE, &dbi), "open historical DBI");
    unsigned flags;
    check_mdbx(mdbx_dbi_flags(txn, dbi, &flags), "inspect historical flags");
    require(flags == expected_flags, "unexpected DBI flags (including DUPSORT)");
    MDBX_stat stat;
    check_mdbx(mdbx_dbi_stat(txn, dbi, &stat, sizeof(stat)), "inspect historical DBI");
    require(stat.ms_entries == count, "unexpected inventory or row count");
    std::uint64_t sequence;
    check_mdbx(mdbx_dbi_sequence(txn, dbi, &sequence, 0), "inspect historical sequence");
    require(sequence == 0, "cannot discard a DBI sequence");
    return dbi;
}

struct Export {
    const char* path;

    template<class Key>
    void run(const Claim& claim) const {
        // Old BaseTable constructors start a writer. Borrow the managed
        // read-only snapshot directly for this physical inventory instead.
        require(std::ifstream(path, std::ios::binary).good(), "missing source file");
        mdbxc::Config config;
        config.pathname = path;
        config.read_only = true;
        config.no_subdir = true;
        config.page_size = 4096;
        auto connection = mdbxc::Connection::create(config);
        {
            auto reader = connection->transaction(mdbxc::TransactionMode::READ_ONLY);
            auto* txn = reader.handle();
            require((mdbx_txn_flags(txn) & MDBX_TXN_RDONLY) != 0, "expected read-only transaction");
            MDBX_canary canary;
            check_mdbx(mdbx_canary_get(txn, &canary), "read historical canary");
            require(!(canary.x || canary.y || canary.z || canary.v), "cannot discard canary metadata");
            inspect(txn, nullptr, MDBX_DB_DEFAULTS, 1);
            const auto dbi = inspect(txn, "rows", mdbxc::get_mdbx_flags<Key>(), claim.count);
            MDBX_cursor* opened = nullptr;
            check_mdbx(mdbx_cursor_open(txn, dbi, &opened), "open historical cursor");
            std::unique_ptr<MDBX_cursor, decltype(&mdbx_cursor_close)> cursor(opened, &mdbx_cursor_close);
            std::cout << claim.header();
            MDBX_val raw, data;
            int rc = mdbx_cursor_get(opened, &raw, &data, MDBX_FIRST);
            std::size_t count = 0;
            Key previous{};
            while (rc == MDBX_SUCCESS) {
                require(count < claim.count, "more rows than expected");
                const Key key = decode<Key>(raw);
                mdbxc::SerializeScratch current, prior;
                const auto encoded = mdbxc::serialize_key(key, current);
                require(encoded.iov_len == raw.iov_len &&
                        std::memcmp(encoded.iov_base, raw.iov_base, raw.iov_len) == 0,
                        "non-canonical v1.0.1 key");
                if (count) {
                    const auto prev = mdbxc::serialize_key(previous, prior);
                    require(mdbx_cmp(txn, dbi, &prev, &encoded) < 0, "unexpected source key order");
                }
                const auto value = mdbxc::deserialize_value<std::uint32_t>(data);
                std::cout.write(reinterpret_cast<const char*>(&key), sizeof(key));
                std::cout.write(reinterpret_cast<const char*>(&value), sizeof(value));
                previous = key;
                ++count;
                rc = mdbx_cursor_get(opened, &raw, &data, MDBX_NEXT);
            }
            if (rc != MDBX_NOTFOUND) check_mdbx(rc, "scan historical rows");
            require(count == claim.count, "incomplete historical scan");
        }
        connection->disconnect();
        std::cout << "END\n" << std::flush;
        require(std::cout.good(), "incomplete transfer");
    }
};
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 6, "use the migrate.py driver");
        require(mdbx_version.major == 0 && mdbx_version.minor == 13 && mdbx_version.patch == 7 &&
                mdbx_version.git.commit &&
                std::strcmp(mdbx_version.git.commit, "566b0f93c7c9a3bdffb8fb3dc0ce8ca42641bd72") == 0,
                "wrong historical native library");
#ifdef _WIN32
        require(_setmode(_fileno(stdout), _O_BINARY) != -1, "cannot open binary output");
#endif
        Claim(argv + 2).dispatch(Export{argv[1]});
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "v1.0.1 export refused: " << e.what() << '\n';
        return 1;
    }
}
