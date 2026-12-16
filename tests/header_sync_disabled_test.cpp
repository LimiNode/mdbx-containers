#include <mdbx_containers/sync.hpp>

#ifndef MDBXC_SYNC_ENABLED
#error "sync.hpp must define MDBXC_SYNC_ENABLED when it is omitted by callers"
#endif

#if MDBXC_SYNC_ENABLED
#error "header_sync_disabled_test must be compiled without enabling sync"
#endif

#include <mdbx_containers.hpp>

#include "test_assert.hpp"

int main() {
    MDBXC_TEST_ASSERT(MDBXC_SYNC_ENABLED == 0);

    mdbxc::Config config;
    config.max_dbs = 4;
    MDBXC_TEST_ASSERT(config.max_dbs == 4);

    const mdbxc::VectorMetric metric = mdbxc::VectorMetric::COSINE;
    MDBXC_TEST_ASSERT(metric == mdbxc::VectorMetric::COSINE);

    config.pathname = "no_sync.mdbx";
    config.no_subdir = true;
    config.max_dbs = 12;
    auto conn = mdbxc::Connection::create(config);
    mdbxc::KeyTable<int> keys(conn, "keys");
    mdbxc::ValueTable<int> value(conn, "value");
    mdbxc::SequenceTable<int> sequence(conn, "sequence");
    mdbxc::MetadataTable metadata(conn, "metadata");
    mdbxc::KeyMultiValueTable<int, int> multi(conn, "multi");
    auto txn = conn->transaction();
    keys.insert(1, txn);
    value.set(2, txn);
    const auto id = sequence.append(3, txn);
    metadata.set_string("key", "text", txn);
    multi.insert(4, 5, txn);
    multi.erase(4, 5, txn);
    txn.commit();
    MDBXC_TEST_ASSERT(keys.contains(1) && value.get() == 2);
    MDBXC_TEST_ASSERT(sequence.at(id) == 3 && metadata.get_string("key") == "text");
    MDBXC_TEST_ASSERT(!multi.contains(4));

    return 0;
}
