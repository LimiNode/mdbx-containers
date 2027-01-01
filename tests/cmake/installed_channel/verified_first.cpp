#include <mdbx_containers/sync/verified.hpp>

#if defined(MDBX_CONTAINERS_HEADER_SYNC_ADAPTERS_HPP_INCLUDED) || \
    defined(MDBX_CONTAINERS_HEADER_TABLES_HPP_INCLUDED) || \
    defined(MDBX_CONTAINERS_HEADER_VECTOR_HPP_INCLUDED)
#error "The MXVO entry point should not pull in the full adapter, table or vector API"
#endif

namespace vo = mdbxc::sync::verified;
static_assert(sizeof(vo::Node) > 0 && sizeof(vo::Worker) > 0 && sizeof(vo::Authority::Lease) > 0,
              "MXVO must be usable without any other project header");

#include <mdbx_containers/sync.hpp>

static_assert(sizeof(mdbxc::sync::VectorStoreLogicalAdapter) > 0,
              "The full adapter API must still be available after including sync.hpp");

decltype(&vo::Message::overhead) sync_first_overhead();
vo::Bytes sync_first_encode(const vo::Message& message);

int main() {
    if (sync_first_overhead() != &vo::Message::overhead) return 1;
    vo::Message hello;
    hello.scope.db.fill(4);
    hello.scope.origin.fill(5);
    hello.scope.partition.fill(6);
    hello.scope.incarnation.fill(7);
    hello.scope.epoch = 1;
    hello.receiver.fill(1);
    hello.source_session.fill(2);
    hello.attempt.fill(3);
    hello.limit = vo::Limits().message_bytes;
    const auto decoded = vo::Message::decode(sync_first_encode(hello), hello.limit);
    return decoded.scope == hello.scope && decoded.attempt == hello.attempt &&
           decoded.receiver == hello.receiver ? 0 : 1;
}
