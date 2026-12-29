// Standalone qualification. Never open an application path or assume
// that observing an unsafe outcome qualifies a checked-open implementation.
#include <mdbx_containers/KeyValueTable.hpp>
#include <mdbx_containers/KeyTable.hpp>

#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

namespace {
using I = std::int32_t;
using U = std::uint32_t;
using SignedMap = mdbxc::KeyValueTable<I, U>;
using UnsignedMap = mdbxc::KeyValueTable<U, U>;
using UnsignedSet = mdbxc::KeyTable<U>;
using Connection = std::shared_ptr<mdbxc::Connection>;
const I minimum = (std::numeric_limits<I>::min)();

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

void verify(const Connection& conn, bool missing) {
    auto reader = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
#   if defined(MDBXC_TEST_CHECKED_STORAGE)
    require(conn->checked_storage(), "acceptance requires checked storage");
    MDBX_dbi formats;
    mdbxc::check_mdbx(mdbx_dbi_open(reader.handle(), "_mdbxc_formats", MDBX_DB_DEFAULTS, &formats), "catalog");
    MDBX_val key = mdbxc::SerializeScratch::view("rows", 4), value;
    mdbxc::check_mdbx(mdbx_get(reader.handle(), formats, &key, &value), "signed association");
    require(value.iov_len == 12 && std::memcmp(value.iov_base, "\0\0\0\0\0\0\0\1\0\0\0\1", 12) == 0,
            "expected incarnation 1 revision 1");
#   endif
    auto rows = SignedMap::open_existing(conn, "rows", reader);
    require(rows.at(0, reader) == 111u, "signed zero changed");
    require(rows.count(reader) == (missing ? 1u : 2u), "unexpected row count");
    require(rows.contains(minimum, reader) == !missing, "unexpected signed minimum");
    if (!missing) require(rows.at(minimum, reader) == 222u, "minimum changed");
    reader.commit();
}

template<class Table>
void erase_zero(const Connection& conn, Table& other, const std::string& action) {
    if (action == "read") return;
    if (action == "automatic") {
        require(other.erase(0u), "automatic erase missed");
        return;
    }
    auto writer = conn->transaction();
    require(other.erase(0u, writer), "external erase missed");
    if (action == "rollback") writer.rollback();
    else writer.commit();
}

// Count only an incompatibility at open, not an unrelated read or write error.
bool open_alias(const Connection& conn, const std::string& kind, const std::string& action) {
    bool opened = false;
    try {
        if (kind == "strict") {
            auto reader = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
            auto other = UnsignedMap::open_existing(conn, "rows", reader);
            opened = true;
            require(other.at(0u, reader) == 222u, "unexpected strict alias read");
            reader.commit();
            erase_zero(conn, other, action);
        } else if (kind == "ordinary") {
            UnsignedMap other(conn, "rows", MDBX_DB_DEFAULTS);
            opened = true;
            require(other.at(0u) == 222u, "unexpected ordinary alias read");
            erase_zero(conn, other, action);
        } else {
            UnsignedSet other(conn, "rows", MDBX_DB_DEFAULTS);
            opened = true;
            require(other.contains(0u), "unexpected set alias read");
            erase_zero(conn, other, action);
        }
    } catch (const mdbxc::MdbxException& error) {
        if (opened || error.error_code() != MDBX_INCOMPATIBLE) throw;
        return false;
    }
    return true;
}
} // namespace

int main(int argc, char** argv) try {
    require(argc == 5, "usage: alias (control|compatible|observe|checked) (strict|ordinary|set) "
                        "(read|automatic|external|rollback) (tracked|untracked)");
    const std::string mode(argv[1]), kind(argv[2]), action(argv[3]), tracking(argv[4]);
    require(mode == "control" || mode == "compatible" || mode == "observe" ||
            mode == "checked", "unexpected mode");
    require(kind == "strict" || kind == "ordinary" || kind == "set", "unexpected wrapper");
    require(action == "read" || action == "automatic" || action == "external" ||
            action == "rollback", "unexpected action");
    require(tracking == "tracked" || tracking == "untracked", "unexpected tracking policy");

    mdbxc::Config cfg;
    cfg.pathname = "alias.mdbx";
    cfg.relative_to_exe = false;
    cfg.max_dbs = 8;
    cfg.track_table_bindings = tracking == "tracked";
#   if defined(MDBXC_TEST_CHECKED_STORAGE)
    cfg.storage_mode = mdbxc::StorageMode::InitializeEmpty;
#   endif
    if (mode == "compatible") {
        {
            const auto conn = mdbxc::Connection::create(cfg);
            auto writer = conn->transaction();
            UnsignedMap::create_only(conn, "unsigned", writer, {{0u, 111u}});
            writer.commit();
        }
        cfg.read_only = true;
#       if defined(MDBXC_TEST_CHECKED_STORAGE)
        cfg.storage_mode = mdbxc::StorageMode::Checked;
#       endif
        const auto conn = mdbxc::Connection::create(cfg);
        auto reader = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        auto same = UnsignedMap::open_existing(conn, "unsigned", reader);
        require(same.at(0u, reader) == 111u && same.count(reader) == 1u,
                "compatible unsigned map denied or changed");
        reader.commit();
        return 0;
    }
    bool admitted = false;
    {
        auto conn = mdbxc::Connection::create(cfg);
        auto writer = conn->transaction();
        SignedMap::create_only(conn, "rows", writer, {{0, 111u}, {minimum, 222u}});
        writer.commit();
        verify(conn, false);
        if (mode != "control" && action != "read") admitted = open_alias(conn, kind, action);
    }

    cfg.read_only = true;
#   if defined(MDBXC_TEST_CHECKED_STORAGE)
    cfg.storage_mode = mdbxc::StorageMode::Checked;
#   endif
    if (mode != "control" && action == "read") {
        const auto observer = mdbxc::Connection::create(cfg);
        admitted = open_alias(observer, kind, action);
    }
    // On today's untracked ordinary open there is no comparator provenance
    // for a subsequent strict open in that connection. Verify independently.
    const auto conn = mdbxc::Connection::create(cfg);
    const bool removed = admitted && (action == "automatic" || action == "external");
    verify(conn, removed);
    std::cout << kind << " action=" << action << " tracking=" << tracking
              << " incompatible-open=" << (admitted ? "accepted" : "not accepted")
              << " reopened-minimum=" << (removed ? "missing" : "preserved") << '\n';
    if (mode == "checked" && admitted) {
        std::cerr << "Checked mode must refuse incompatible access at open\n";
        return 3;
    }
    if (mode == "observe") require(admitted, "legacy observation is not applicable");
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
