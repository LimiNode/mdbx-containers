// Test fixture only. Compile against the current installed package.
#include <mdbx_containers/KeyValueTable.hpp>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
using Id = std::uint32_t;
using Ref = std::int64_t;
using Rows = mdbxc::KeyValueTable<Id, Ref>;
using Index = mdbxc::KeyValueTable<Ref, Id>;
using Groups = mdbxc::KeyValueTable<std::uint64_t, Id>;
using State = mdbxc::KeyValueTable<Id, Id>;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

// This application replaces distinct DUPSORT (group, id) pairs with
// unique composite keys. It does not accept repeated identical pairs.
std::uint64_t group_key(Id group, Id id) {
    return (std::uint64_t(group) << 32) | id;
}

void transfer(const mdbxc::Config& cfg, bool create, bool aborted) {
    auto db = mdbxc::Connection::create(cfg);
    if (create) {
        auto setup = db->transaction();
        Rows::create_only(db, "rows", setup);
        Index::create_only(db, "by_ref", setup);
        Groups::create_only(db, "members", setup);
        State::create_only(db, "state", setup);
        setup.commit();
    }
    auto read = db->transaction(mdbxc::TransactionMode::READ_ONLY);
    require(db->checked_storage() && db->inspect_environment(read).catalog_entries == 5,
            "unexpected target inventory");
    auto rows = Rows::open_existing(db, "rows", read);
    auto refs = Index::open_existing(db, "by_ref", read);
    auto groups = Groups::open_existing(db, "members", read);
    auto state = State::open_existing(db, "state", read);
    if (aborted) {
        require(!rows.count(read) && !refs.count(read) && !groups.count(read) && !state.count(read),
                "partial commit");
        return;
    }
    if (create) read.commit();
    auto tx = create ? db->transaction() : std::move(read);
    Id next;
    require(static_cast<bool>(std::cin >> next), "missing next ID");
    for (unsigned i = 0; i < 3; ++i) {
        Id id, group;
        Ref ref;
        require((std::cin >> id >> ref >> group) && id && id < next && ref >= 0, "invalid row");
        const auto key = group_key(group, id);
        if (create) {
            require(rows.insert(id, ref, tx) && groups.insert(key, id, tx), "duplicate ID");
            require(!ref || refs.insert(ref, id, tx), "duplicate reference");
        } else {
            require(rows.at(id, tx) == ref && groups.at(key, tx) == id, "row mismatch");
            require(!ref || refs.at(ref, tx) == id, "reference mismatch");
        }
    }
    std::cin >> std::ws;
    require(std::cin.eof() && !std::cin.bad(), "trailing data");
    if (create) require(state.insert(1, next, tx), "sequence conflict");
    require(rows.count(tx) == 3 && refs.count(tx) == 2 && groups.count(tx) == 3 &&
            state.count(tx) == 1 && state.at(1, tx) == next, "incomplete migration");
    require(!rows.contains(2, tx) && !refs.contains(19, tx) && !refs.contains(0, tx),
            "deleted or unassigned reference resurrected");
    require(groups.count_range(group_key(5, 0), group_key(5, UINT32_MAX), tx) == 2,
            "group membership lost");
    tx.commit();
}

void reject_legacy(const mdbxc::Config& cfg) {
    try {
        mdbxc::Connection::create(cfg);
    } catch (const mdbxc::MdbxException& error) {
        if (error.error_code() == MDBX_INCOMPATIBLE) return;
        throw;
    }
    throw std::runtime_error("unmarked storage accepted");
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 3, "expected action and private fixture path");
    const std::string action = argv[1];
    const bool create = action == "create";
    mdbxc::Config cfg;
    cfg.pathname = argv[2];
    cfg.page_size = 4096;
    cfg.max_dbs = 5; // Four application tables and the private inventory.
    cfg.no_subdir = true;
    cfg.read_only = !create;
    cfg.storage_mode = create ? mdbxc::StorageMode::InitializeEmpty : mdbxc::StorageMode::Checked;
    if (action == "legacy") reject_legacy(cfg);
    else {
        require(create || action == "verify" || action == "aborted", "unknown action");
        transfer(cfg, create, action == "aborted");
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
