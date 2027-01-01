#pragma once
#ifndef MDBX_CONTAINERS_HEADER_EXAMPLES_SYNC_24_VERIFIED_BASELINE_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_EXAMPLES_SYNC_24_VERIFIED_BASELINE_HPP_INCLUDED

#include "witness.hpp"
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/KeyOrderedMultiValueTable.hpp>
#include <cstring>

// One application-specific pre-capture image. No inference from user DBI
// flags alone: the independent producer explicitly declares its scope,
// string codecs, ordered prefix and complete inventory.
namespace sample {

inline std::string source_manifest(const Scope& scope) {
    const auto bytes = identity(scope);
    return "demo.1.rows=bytes->bytes;events=bytes->be64+bytes;" +
        std::string(bytes.begin(), bytes.end());
}

inline std::shared_ptr<mdbxc::Connection> image(const std::string& path, bool create) {
    mdbxc::Config cfg;
    cfg.read_only = !create;
    cfg.pathname = path;
    cfg.relative_to_exe = false;
    cfg.page_size = 4096;
    cfg.max_dbs = 3;
    return mdbxc::Connection::create(cfg);
}

inline void write_fixture(const std::string& path, const Scope& scope, bool empty_events) {
    const auto db = image(path, true);
    using Map = mdbxc::KeyValueTable<std::string, std::string>;
    Map manifest(db, "manifest"), rows(db, "rows");
    mdbxc::KeyOrderedMultiValueTable<std::string, std::string> events(db, "events");
    auto txn = db->transaction(mdbxc::TransactionMode::WRITABLE);
    rows.insert_or_assign("p", std::string("\0A", 2), txn);
    if (!empty_events) {
        events.append("t", "z", txn);
        events.append("t", "a", txn);
        events.append("t", "z", txn);
    }
    manifest.insert_or_assign("format", source_manifest(scope), txn);
    txn.commit();
}

// An empty file is not a valid existing image. Build at a new path in
// a private sibling directory, then publish the closed file without
// replacing any existing target (including a zero-length file).
inline void fixture(const std::string& path, const Scope& scope, bool empty_events) {
    struct Staging {
        const std::string dir, data, lock;
        explicit Staging(const std::string& target)
            : dir(target + ".mxvo-fixture"), data(dir + "/image"), lock(data + MDBX_LOCK_SUFFIX) {
            system_check(::mkdir(dir.c_str(), 0700) == 0, "reserve fixture directory");
        }
        ~Staging() {
            ::unlink(lock.c_str());
            ::unlink(data.c_str());
            ::rmdir(dir.c_str());
        }
    } staging(path);
    write_fixture(staging.data, scope, empty_events);
    system_check(::chmod(staging.data.c_str(), 0600) == 0, "restrict fixture permissions");
    system_check(::link(staging.data.c_str(), path.c_str()) == 0, "publish new fixture");
}

inline MDBX_dbi checked_map(MDBX_txn* txn, const char* name, MDBX_db_flags_t flags) {
    MDBX_dbi dbi;
    unsigned actual = 0;
    mdbxc::check_mdbx(mdbx_dbi_open(txn, name, flags, &dbi), "image DBI");
    mdbxc::check_mdbx(mdbx_dbi_flags(txn, dbi, &actual), "image flags");
    check(actual == static_cast<unsigned>(flags), "unexpected image DBI flags");
    return dbi;
}

inline std::vector<vo::Mutation> snapshot(const std::string& path, const Scope& scope,
                                         std::size_t remaining) {
    const auto db = image(path, false);
    auto txn = db->transaction(mdbxc::TransactionMode::READ_ONLY);
    auto raw = txn.handle();
    check(db->inspect_environment(txn).page_size == 4096, "unexpected source page size");
    const auto catalog = checked_map(raw, nullptr, MDBX_DB_DEFAULTS);
    const auto manifest = checked_map(raw, "manifest", MDBX_DB_DEFAULTS);
    MDBX_stat stat{};
    mdbxc::check_mdbx(mdbx_dbi_stat(raw, catalog, &stat, sizeof(stat)), "image inventory");
    check(stat.ms_entries == 3, "incomplete or unknown source inventory");
    mdbxc::check_mdbx(mdbx_dbi_stat(raw, manifest, &stat, sizeof(stat)), "image manifest");
    check(stat.ms_entries == 1, "unexpected source manifest");
    char format[] = "format";
    MDBX_val key{}, value{};
    key.iov_base = format;
    key.iov_len = sizeof(format) - 1;
    mdbxc::check_mdbx(mdbx_get(raw, manifest, &key, &value), "image declaration");
    const auto expected = source_manifest(scope);
    check(value.iov_len == expected.size() &&
          !std::memcmp(value.iov_base, expected.data(), expected.size()), "foreign source format");
    std::vector<vo::Mutation> rows;
    for (const bool ordered : {false, true}) {
        const auto dbi = checked_map(raw, ordered ? "events" : "rows",
                                     ordered ? MDBX_DUPSORT : MDBX_DB_DEFAULTS);
        MDBX_cursor* ptr = nullptr;
        mdbxc::check_mdbx(mdbx_cursor_open(raw, dbi, &ptr), "source cursor");
        std::unique_ptr<MDBX_cursor, decltype(&mdbx_cursor_close)> cursor(ptr, mdbx_cursor_close);
        std::string last;
        std::uint64_t position = 0;
        int rc;
        while ((rc = mdbx_cursor_get(ptr, &key, &value, MDBX_NEXT)) == MDBX_SUCCESS) {
            vo::require(rows.size() < mdbxc::sync::CodecBounds().max_ops_per_batch &&
                        key.iov_len <= remaining && value.iov_len <= remaining - key.iov_len,
                        vo::Status::Limit, "pre-capture image exceeds single-frame limit");
            remaining -= key.iov_len + value.iov_len;
            const auto key_bytes = static_cast<const char*>(key.iov_base);
            std::string name(key.iov_len ? key_bytes : "", key.iov_len);
            const auto data = static_cast<const std::uint8_t*>(value.iov_base);
            if (ordered) {
                if (name != last) position = 0;
                check(value.iov_len >= 8 && mdbxc::sync::detail::read_u64_be(data) == position,
                      "invalid ordered source image");
                last = name;
                ++position;
            }
            const auto skip = ordered ? 8u : 0u;
            const auto payload = value.iov_len > skip ?
                reinterpret_cast<const char*>(data + skip) : "";
            rows.push_back({ordered ? vo::Mutation::Type::Append : vo::Mutation::Type::Put,
                            std::move(name), std::string(payload, value.iov_len - skip)});
        }
        check(rc == MDBX_NOTFOUND, "source cursor stopped early");
    }
    return rows;
}

} // namespace sample
#endif // MDBX_CONTAINERS_HEADER_EXAMPLES_SYNC_24_VERIFIED_BASELINE_HPP_INCLUDED
