// Test fixture only. Compile with v1.0.1 and its own native provider.
#include <mdbx_containers.hpp>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
using Id = std::uint32_t;
using Ref = std::int64_t;
using mdbxc::check_mdbx;
const MDBX_db_flags_t groups_flags = MDBX_INTEGERKEY | MDBX_DUPSORT | MDBX_DUPFIXED | MDBX_INTEGERDUP;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// One membership per row. v1.0.1 did not implement the multi-value
// wrapper, so the historical application owns this native DUPSORT DBI.
void generate(const mdbxc::Config& cfg, bool stale) {
    require(!std::ifstream(cfg.pathname.c_str()).good(), "fixture exists");
    auto db = mdbxc::Connection::create(cfg);
    mdbxc::KeyValueTable<Id, Ref> rows(db, "rows");
    mdbxc::KeyValueTable<Ref, Id> index(db, "by_ref");
    mdbxc::KeyValueTable<Id, Id> state(db, "state");
    auto tx = db->transaction();
    MDBX_dbi groups;
    check_mdbx(mdbx_dbi_open(tx.handle(), "groups", groups_flags | MDBX_CREATE, &groups), "groups");
    const auto put = [&rows, &index, &tx, groups](Id id, Ref ref, Id group) {
        require(rows.insert(id, ref, tx) && (!ref || index.insert(ref, id, tx)), "insert");
        mdbxc::SerializeScratch key_buf, value_buf;
        auto key = mdbxc::serialize_key(group, key_buf);
        auto data = mdbxc::serialize_key(id, value_buf);
        check_mdbx(mdbx_put(tx.handle(), groups, &key, &data, MDBX_NODUPDATA), "membership");
    };
    put(1, 42, 5);
    put(2, 19, 9);
    put(3, INT64_MAX, 5);
    put(7, 0, 8); // No reference assigned.
    require(rows.erase(2, tx) && index.erase(19, tx), "delete");
    mdbxc::SerializeScratch scratch;
    auto key = mdbxc::serialize_key(Id(9), scratch);
    check_mdbx(mdbx_del(tx.handle(), groups, &key, nullptr), "delete group");
    require(state.insert(1, 13, tx), "sequence with reserved IDs");
    if (stale) index.insert_or_assign(42, 3, tx); // Right count, wrong owner.
    tx.commit();
}

template<class T>
T number(const MDBX_val& raw) {
    T value;
    require(raw.iov_len == sizeof value, "wrong historical width");
    std::memcpy(&value, raw.iov_base, sizeof value);
    return value;
}

MDBX_dbi inspect(MDBX_txn* tx, const char* name, unsigned expected, std::size_t count) {
    MDBX_dbi dbi;
    unsigned flags;
    MDBX_stat stat;
    check_mdbx(mdbx_dbi_open(tx, name, MDBX_DB_ACCEDE, &dbi), "open historical DBI");
    check_mdbx(mdbx_dbi_flags(tx, dbi, &flags), "flags");
    check_mdbx(mdbx_dbi_stat(tx, dbi, &stat, sizeof stat), "stat");
    require(flags == expected && stat.ms_entries == count, "unexpected historical inventory");
    std::uint64_t sequence;
    check_mdbx(mdbx_dbi_sequence(tx, dbi, &sequence, 0), "inspect historical sequence");
    require(!sequence, "unknown DBI sequence");
    return dbi;
}

template<class Key>
Id lookup(MDBX_txn* tx, MDBX_dbi dbi, Key key) {
    mdbxc::SerializeScratch scratch;
    auto encoded = mdbxc::serialize_key(key, scratch);
    MDBX_val data;
    check_mdbx(mdbx_get(tx, dbi, &encoded, &data), "historical lookup");
    return number<Id>(data);
}

template<class Visitor>
void scan(MDBX_txn* tx, MDBX_dbi dbi, Visitor visit) {
    MDBX_cursor* opened = nullptr;
    check_mdbx(mdbx_cursor_open(tx, dbi, &opened), "open historical cursor");
    std::unique_ptr<MDBX_cursor, decltype(&mdbx_cursor_close)> cursor(opened, &mdbx_cursor_close);
    MDBX_val key, data;
    int rc = mdbx_cursor_get(opened, &key, &data, MDBX_FIRST);
    while (rc == MDBX_SUCCESS) {
        visit(key, data);
        rc = mdbx_cursor_get(opened, &key, &data, MDBX_NEXT);
    }
    require(rc == MDBX_NOTFOUND, "historical traversal failed");
}

void export_rows(const mdbxc::Config& cfg) {
    // v1.0.1 table constructors attempt a write. Bind and traverse only in
    // this managed read snapshot, not with a known-key or db_load shortcut.
    auto db = mdbxc::Connection::create(cfg);
    auto reader = db->transaction(mdbxc::TransactionMode::READ_ONLY);
    auto* tx = reader.handle();
    MDBX_canary canary;
    check_mdbx(mdbx_canary_get(tx, &canary), "read historical canary");
    require(!(canary.x || canary.y || canary.z || canary.v), "unknown canary metadata");
    inspect(tx, nullptr, MDBX_DB_DEFAULTS, 4);
    const auto rows = inspect(tx, "rows", MDBX_INTEGERKEY, 3);
    const auto refs = inspect(tx, "by_ref", MDBX_INTEGERKEY, 2);
    const auto state = inspect(tx, "state", MDBX_INTEGERKEY, 1);
    const auto groups = inspect(tx, "groups", groups_flags, 3);
    std::map<Id, Id> membership;
    scan(tx, groups, [&membership](const MDBX_val& group, const MDBX_val& id) {
        require(membership.emplace(number<Id>(id), number<Id>(group)).second, "duplicate membership");
    });
    std::cout << lookup(tx, state, Id(1)) << '\n';
    std::size_t indexed = 0;
    scan(tx, rows, [tx, refs, &membership, &indexed](const MDBX_val& key, const MDBX_val& value) {
        const auto id = number<Id>(key);
        const auto ref = number<Ref>(value);
        require(id && ref >= 0, "invalid source row");
        if (ref) {
            require(lookup(tx, refs, ref) == id, "wrong historical reference");
            ++indexed;
        }
        std::cout << id << ' ' << ref << ' ' << membership.at(id) << '\n';
        membership.erase(id);
    });
    require(indexed == 2 && membership.empty(), "orphaned index entry");
    require(std::cout.good(), "incomplete transfer");
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 3, "expected action and private fixture path");
    const std::string action = argv[1];
    mdbxc::Config cfg;
    cfg.pathname = argv[2];
    cfg.page_size = 4096;
    cfg.no_subdir = true;
    cfg.read_only = action == "export";
    if (cfg.read_only) export_rows(cfg);
    else {
        require(action == "seed" || action == "stale", "unknown action");
        generate(cfg, action == "stale");
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
