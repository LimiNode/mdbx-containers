#include <mdbx_containers/sync.hpp>
#include <mdbx_containers/sync/verified.hpp>

namespace vo = mdbxc::sync::verified;

decltype(&vo::Message::overhead) sync_first_overhead() {
    return &vo::Message::overhead;
}

vo::Bytes sync_first_encode(const vo::Message& message) {
    return message.encode();
}
