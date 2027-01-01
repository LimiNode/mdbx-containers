#include <mdbx_containers/KeyValueTable.hpp>
#include "test_assert.hpp"
#include <string>

#ifdef _WIN32
# include <process.h>
#else
# include <cerrno>
# include <sys/wait.h>
# include <unistd.h>
#endif

namespace {

using mdbxc::Connection;
using Rows = mdbxc::KeyValueTable<int, int>;

mdbxc::Config config() {
    mdbxc::Config cfg;
    cfg.pathname = "shared.mdbx";
    return cfg;
}

void join_owner(const std::string& mode) {
    auto cfg = config();
    cfg.read_only = true;
    {
        auto conn = Connection::create(cfg);
        MDBXC_TEST_ASSERT(Rows(conn, "rows").at(1) == 23);
    }
    cfg.read_only = false;
    Connection writer;
    if (mode == "strict") {
        cfg.size_now = 16 * 1024 * 1024;
        try {
            writer.connect(cfg);
        } catch (const mdbxc::MdbxException& error) {
            MDBXC_TEST_ASSERT(error.error_code() == MDBX_INCOMPATIBLE);
        }
        MDBXC_TEST_ASSERT(!writer.is_connected());
        return;
    }
    const bool relaxed = mode == "relaxed";
    cfg.sync_durable = !relaxed;
    writer.connect(cfg);
    auto txn = writer.transaction();
    MDBXC_TEST_ASSERT(writer.inspect_environment(txn).relaxed_sync == relaxed);
    txn.commit();
}

// A fresh process joins the already-open native environment. No file
// polling, sleeps, inherited Connection or shell command interpolation.
void run_child(const char* exe, const char* mode) {
#ifdef _WIN32
    const auto quoted = std::string("\"") + exe + "\"";
    MDBXC_TEST_ASSERT(_spawnl(_P_WAIT, exe, quoted.c_str(), mode, static_cast<char*>(nullptr)) == 0);
#else
    const pid_t child = fork();
    MDBXC_TEST_ASSERT(child >= 0);
    if (!child) {
        execl(exe, exe, mode, static_cast<char*>(nullptr));
        _exit(127);
    }
    int status = 0;
    pid_t result;
    do { result = waitpid(child, &status, 0); } while (result == -1 && errno == EINTR);
    MDBXC_TEST_ASSERT(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
#endif
}

void check_owner(const char* exe, MDBX_env_flags_t mode) {
    const auto cfg = config();
    MDBX_env* owner = nullptr;
    mdbxc::check_mdbx(mdbx_env_create(&owner), "Create owner");
    mdbxc::check_mdbx(mdbx_env_set_maxdbs(owner, 10), "Prepare owner");
    mdbxc::check_mdbx(mdbx_env_open(owner, cfg.pathname.c_str(), MDBX_NOSUBDIR | mode, 0), "Open owner");
    unsigned flags = 0;
    mdbxc::check_mdbx(mdbx_env_get_flags(owner, &flags), "Check owner");
    MDBXC_TEST_ASSERT((flags & mode) == static_cast<unsigned>(mode));
    if (mode != MDBX_SYNC_DURABLE) {
        MDBX_envinfo before{}, after{};
        mdbxc::check_mdbx(mdbx_env_info_ex(owner, nullptr, &before, sizeof(before)), "Before rejection");
        run_child(exe, "strict");
        mdbxc::check_mdbx(mdbx_env_info_ex(owner, nullptr, &after, sizeof(after)), "After rejection");
        MDBXC_TEST_ASSERT(before.mi_geo.current == after.mi_geo.current &&
                          before.mi_geo.upper == after.mi_geo.upper &&
                          before.mi_recent_txnid == after.mi_recent_txnid);
    }
    run_child(exe, mode == MDBX_SYNC_DURABLE ? "durable" : "relaxed");
    mdbxc::check_mdbx(mdbx_env_close(owner), "Release owner");

    // With no earlier writer, both policies use the ordinary durable default.
    for (bool require_durable : {true, false}) {
        auto reopen = cfg;
        reopen.sync_durable = require_durable;
        auto conn = Connection::create(reopen);
        Rows rows(conn, "rows");
        auto txn = conn->transaction();
        MDBXC_TEST_ASSERT(!conn->inspect_environment(txn).relaxed_sync);
        MDBXC_TEST_ASSERT(rows.at(1, txn) == 23);
        rows.insert_or_assign(2, 42, txn);
        txn.commit();
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 2) {
        join_owner(argv[1]);
        return 0;
    }
    Rows(config(), "rows").insert_or_assign(1, 23);
    check_owner(argv[0], MDBX_SYNC_DURABLE);
    check_owner(argv[0], MDBX_SAFE_NOSYNC);
    check_owner(argv[0], MDBX_NOMETASYNC);
}
