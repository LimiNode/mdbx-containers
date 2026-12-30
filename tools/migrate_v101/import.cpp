// Build only against the new, installed package.
#include <mdbx_containers/KeyValueTable.hpp>
#include "transfer.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <memory>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

namespace {
using migration::Claim;
using migration::require;
using Metadata = mdbxc::KeyValueTable<std::string, std::string>;
using Connection = mdbxc::Connection;
using Mode = mdbxc::StorageMode;

const char schema[] = "rows-by-value/1";

void expect_bytes(const std::string& expected) {
    std::string actual(expected.size(), '\0');
    require(std::cin.read(&actual[0], static_cast<std::streamsize>(actual.size())) &&
            expected == actual, "mismatched or truncated transfer");
}

template<class T>
T read_scalar() {
    T value;
    require(static_cast<bool>(std::cin.read(reinterpret_cast<char*>(&value), sizeof(T))),
            "truncated row");
    return value;
}

void new_directory(const char* path) {
#ifdef _WIN32
    const int rc = _mkdir(path);
#else
    const int rc = mkdir(path, 0700);
#endif
    require(rc == 0, "cannot create new candidate directory (never reuse a path)");
}

// A static index for this copy, not a maintained secondary index. Source
// cursor ordinals disambiguate equal values without losing multiplicity.
std::uint64_t position(std::size_t ordinal, std::uint32_t value) {
    return (std::uint64_t(value) << 32) | ordinal;
}

template<class Key>
struct Copy {
    using Rows = mdbxc::KeyValueTable<Key, std::uint32_t>;
    using Index = mdbxc::KeyValueTable<std::uint64_t, Key>;
    using Records = std::vector<std::pair<Key, std::uint32_t>>;
    Records expected;

    template<class Visitor>
    void receive(const Claim& claim, Visitor visit) {
        expected.reserve(claim.count);
        for (std::size_t ordinal = 0; ordinal < claim.count; ++ordinal) {
            const Key key = read_scalar<Key>();
            require(std::isfinite(key), "non-finite key");
            const auto value = read_scalar<std::uint32_t>();
            const Key canonical = key == 0 ? Key(0) : key;
            visit(ordinal, key, value);
            expected.emplace_back(canonical, value);
        }
        expect_bytes("END\n");
        require(std::cin.peek() == EOF && !std::cin.bad(), "trailing bytes or input failure");
    }

    void create(const Claim& claim, mdbxc::Config config) {
        config.storage_mode = Mode::InitializeEmpty;
        auto conn = Connection::create(config);
        // Only a private, fresh directory is writable. An interrupted attempt
        // can leave an empty schema but must not publish a partial data set.
        {
            auto setup = conn->transaction();
            Rows::create_only(conn, "rows", setup);
            Index::create_only(conn, "by_value", setup);
            Metadata::create_only(conn, "metadata", setup);
            setup.commit();
        }
        {
            auto reader = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
            auto rows = Rows::open_existing(conn, "rows", reader);
            auto index = Index::open_existing(conn, "by_value", reader);
            auto metadata = Metadata::open_existing(conn, "metadata", reader);
            reader.commit();
            auto writer = conn->transaction();
            receive(claim, [&rows, &index, &writer](std::size_t n, Key key, std::uint32_t value) {
                require(rows.insert(key, value, writer), "duplicate logical key (including -0 and +0)");
                require(index.insert(position(n, value), key == 0 ? Key(0) : key, writer), "duplicate index key");
                if (!n) std::cout << "First row staged, not committed\n" << std::flush;
            });
            require(metadata.insert("source", claim.header(), writer) &&
                    metadata.insert("schema", schema, writer), "metadata conflict");
            writer.commit();
        }
        conn->disconnect();
    }

    void verify_contents(const Claim& claim, const std::shared_ptr<Connection>& conn) {
        auto txn = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        require(conn->checked_storage() && conn->inspect_environment(txn).catalog_entries == 4,
                "unexpected target inventory");
        const auto rows = Rows::open_existing(conn, "rows", txn);
        const auto index = Index::open_existing(conn, "by_value", txn);
        const auto metadata = Metadata::open_existing(conn, "metadata", txn);
        require(metadata.count(txn) == 2 && metadata.at("source", txn) == claim.header() &&
                metadata.at("schema", txn) == schema, "metadata mismatch");
        require(rows.count(txn) == claim.count && index.count(txn) == claim.count, "row count mismatch");
        for (std::size_t n = 0; n < expected.size(); ++n) {
            const auto& row = expected[n];
            require(rows.at(row.first, txn) == row.second, "logical value mismatch");
            const auto indexed = index.at(position(n, row.second), txn);
            require(indexed == row.first && (indexed != 0 || !std::signbit(indexed)),
                    "secondary index mismatch");
        }
        std::sort(expected.begin(), expected.end());
        using Limits = std::numeric_limits<Key>;
        std::size_t seen = 0;
        const auto check = [this, &seen](Key key, std::uint32_t value) {
            require(seen < expected.size() && expected[seen] == std::make_pair(key, value),
                    "wrong key, value or order");
            ++seen;
            return true;
        };
        require(rows.for_each_range(Limits::lowest(), (Limits::max)(), check, txn) && seen == expected.size(),
                "incomplete range");
        const auto non_positive = std::count_if(expected.begin(), expected.end(),
            [](const typename Records::value_type& row) { return row.first <= 0; });
        require(rows.count_range(Limits::lowest(), Key(0), txn) == static_cast<std::size_t>(non_positive),
                "inclusive range mismatch");
    }

    void verify(const Claim& claim, mdbxc::Config config) {
        config.read_only = true;
        config.storage_mode = Mode::Checked;
        auto conn = Connection::create(config);
        verify_contents(claim, conn);
        conn->disconnect();
    }
};

struct Import {
    const char* directory;
    bool create;

    template<class Key>
    void run(const Claim& claim) const {
        expect_bytes(claim.header());
        mdbxc::Config cfg;
        cfg.pathname = std::string(directory) + "/data.mdbx";
        cfg.no_subdir = true;
        cfg.page_size = 4096;
        cfg.growth_step = 1024 * 1024;
        cfg.max_dbs = 4;
        Copy<Key> copy;
        if (create) {
            new_directory(directory);
            copy.create(claim, cfg);
        } else {
            copy.receive(claim, [](std::size_t, Key, std::uint32_t) {});
        }
        copy.verify(claim, cfg);
        std::cout << "Checked reopen verified: rows=" << claim.count
                  << ", points, order, ranges, by_value and metadata\n";
    }
};
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 7, "use the migrate.py driver");
        const std::string operation = argv[1];
        require(operation == "create" || operation == "verify", "invalid operation");
#ifdef _WIN32
        require(_setmode(_fileno(stdin), _O_BINARY) != -1, "cannot open binary input");
#endif
        Claim(argv + 3).dispatch(Import{argv[2], operation == "create"});
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Migration refused: " << e.what() << '\n';
        return 1;
    }
}
