// Compiled only against the published v1.0.1 headers and their native pin.
#include <mdbx_containers.hpp>
#include <cstdint>
#include <limits>
#include <stdexcept>

int main() {
    mdbxc::Config cfg;
    cfg.pathname = "copy.mdbx";
    cfg.page_size = 4096;
    cfg.no_subdir = true;
    auto conn = mdbxc::Connection::create(cfg);
    using U = std::uint32_t;
    using Wide = std::uint64_t;
    mdbxc::KeyValueTable<U, U> narrow(conn, "narrow");
    mdbxc::KeyValueTable<Wide, U> wide(conn, "wide");
    auto txn = conn->transaction();
    if (!narrow.insert(0, 111, txn) || !narrow.insert(U(1) << 31, 222, txn) ||
        !wide.insert((Wide(1) << 32) + 7, 333, txn) ||
        !wide.insert((std::numeric_limits<Wide>::max)(), 444, txn))
        throw std::runtime_error("v1.0.1 source did not write the expected rows");
    txn.commit();
    cfg.pathname = "signed.mdbx";
    mdbxc::KeyValueTable<std::int32_t, U> signed_rows(cfg, "rows");
    if (!signed_rows.insert(0, 111) ||
        !signed_rows.insert((std::numeric_limits<std::int32_t>::min)(), 222))
        throw std::runtime_error("v1.0.1 signed fixture failed");
}
