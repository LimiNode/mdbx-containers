#include "test_assert.hpp"
#include <mdbx_containers/KeyValueTable.hpp>
#include <string>
#include <type_traits>
#include <utility>

namespace {

using mdbxc::Config;

// v1.0.1's final argument here meant read_only. A later inserted field
// accepted true as a size limit and silently left the connection writable.
template<class T>
auto accepts_positional(int) -> decltype(
    T{"config.mdbx", -1, -1, -1, 16777216, 16777216, 0, 0, 10, true},
    std::true_type());

template<class>
std::false_type accepts_positional(...);

static_assert(!decltype(accepts_positional<Config>(0))::value,
              "Config must reject the old positional read_only initializer");
static_assert(std::is_nothrow_default_constructible<Config>::value ==
              std::is_nothrow_default_constructible<std::string>::value,
              "Preserve the default construction guarantee");
#if __cplusplus >= 201703L
static_assert(!std::is_aggregate<Config>::value, "Use named settings");
#endif

} // namespace

int main() {
    Config create;
#if __cplusplus >= 201703L
    // Keep the documented decomposition boundary explicit. Applications
    // should access named fields rather than depend on this member count.
    auto& [path, lower, now, upper, growth, shrink, page, readers, dbs,
           dup_limit, read_only, readahead, single_file, durable, writemap,
           relative, bindings, storage] = create;
    MDBXC_TEST_ASSERT(&bindings == &create.track_table_bindings);
    MDBXC_TEST_ASSERT(&storage == &create.storage_mode);
    MDBXC_TEST_ASSERT(!bindings && storage == mdbxc::StorageMode::Unchecked);
#endif
    Config empty{};
    Config reopen = {};
    MDBXC_TEST_ASSERT(!create.read_only && !empty.read_only && !reopen.read_only);
    create.pathname = "data/config.mdbx";
    {
        auto conn = mdbxc::Connection::create(create);
        mdbxc::KeyValueTable<int, int> rows(conn, "rows");
        MDBXC_TEST_ASSERT(rows.insert(1, 42));
    }

    Config copy = create;
    copy.read_only = true;
    Config moved(std::move(copy));
    empty = moved;
    reopen = std::move(empty);
    MDBXC_TEST_ASSERT(reopen.validate() && reopen.pathname == create.pathname);
    MDBXC_TEST_ASSERT(reopen.read_only && reopen.max_dupsort_value_size == -1);

    auto conn = mdbxc::Connection::create(reopen);
    unsigned flags = 0;
    MDBXC_TEST_ASSERT(mdbx_env_get_flags(conn->env_handle(), &flags) == MDBX_SUCCESS);
    MDBXC_TEST_ASSERT((flags & MDBX_RDONLY) != 0);
    mdbxc::KeyValueTable<int, int> rows(conn, "rows", MDBX_DB_DEFAULTS);
    MDBXC_TEST_ASSERT(rows.at(1) == 42);
    bool rejected = false;
    try {
        auto writer = conn->transaction(mdbxc::TransactionMode::WRITABLE);
        writer.rollback();
    } catch (const mdbxc::MdbxException& error) {
        rejected = error.error_code() == MDBX_EACCESS;
    }
    MDBXC_TEST_ASSERT(rejected);
}
