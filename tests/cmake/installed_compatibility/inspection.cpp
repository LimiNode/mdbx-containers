#include <mdbx_containers/TransactionTable.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace mdbxc;

MappedBytes bytes(const std::string& value) {
    return MappedBytes{reinterpret_cast<const unsigned char*>(value.data()), value.size()};
}

void require(bool ok) {
    if (!ok) throw std::runtime_error("inspection experiment changed its result");
}

template<class Action>
std::uint64_t median_ns(unsigned repeats, Action action) {
    using Clock = std::chrono::steady_clock;
    action();
    std::vector<std::uint64_t> samples;
    for (unsigned sample = 0; sample < 9; ++sample) {
        const auto start = Clock::now();
        for (unsigned i = 0; i < repeats; ++i) action();
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
        samples.push_back(static_cast<std::uint64_t>(elapsed.count()) / repeats);
    }
    std::sort(samples.begin(), samples.end());
    return samples[4];
}

void run(unsigned tables, unsigned ordinary) {
    Config cfg;
    cfg.max_dbs = tables + 2;
    cfg.pathname = "catalog-" + std::to_string(tables) + "-" + std::to_string(ordinary) + ".mdbx";
    const auto conn = Connection::create(cfg);
    const std::string target("zz-last"), key("k"), value("v");
    TransactionTable rows;
    auto write = conn->transaction();
    for (unsigned i = 1; i < tables; ++i) {
        require(rows.open(conn, "db-" + std::to_string(i), TableOpenMode::CreateOnly, write) == TableOpenStatus::Opened);
    }
    require(rows.open(conn, target, TableOpenMode::CreateOnly, write) == TableOpenStatus::Opened);
    require(rows.insert(bytes(key), bytes(value), write));
    // MainDB is deliberately mixed. Ordinary rows are not named DBIs.
    MDBX_dbi catalog = 0;
    check_mdbx(mdbx_dbi_open(write.handle(), nullptr, MDBX_DB_DEFAULTS, &catalog), "open catalog");
    for (unsigned i = 0; i < ordinary; ++i) {
        std::string name = "host-" + std::to_string(i);
        MDBX_val host{&name[0], name.size()};
        check_mdbx(mdbx_put(write.handle(), catalog, &host, &host, MDBX_NOOVERWRITE), "host row");
    }
    write.commit();

    auto read = conn->transaction(TransactionMode::READ_ONLY);
    require(conn->named_table_count(read) == tables);
    require(conn->inspect_environment(read).catalog_entries == tables + ordinary);
    const auto inspect = median_ns(32, [&conn, &target, &read]() {
        const auto info = conn->inspect_table(target, read);
        require(info.status == TableStatus::FlagsMatch && info.entries == 1);
    });
    const auto miss = median_ns(2048, [&conn, &read]() {
        require(conn->inspect_table("missing", read).status == TableStatus::Missing);
    });
    const auto bind = median_ns(2048, [&conn, &rows, &target, &read]() {
        require(rows.open(conn, target, TableOpenMode::Existing, read) == TableOpenStatus::Opened);
    });
    ReadBudget budget(ReadLimits{});
    const auto point = median_ns(8192, [&rows, &budget, &key, &read]() {
        require(rows.with_value_view(bytes(key), budget, [](MappedBytes result) {
            return result.size == 1 && result.data[0] == 'v';
        }, read) == ReadStatus::Complete);
    });
    std::cout << tables << ',' << ordinary << ',' << inspect << ',' << miss << ',' << bind << ',' << point << '\n';
}

} // namespace

int main() {
    try {
        std::cout << "tables,ordinary,inspect_hit_ns,absent_ns,tracked_bind_ns,bound_point_ns\n";
        for (const unsigned tables : {1u, 128u}) {
            for (const unsigned ordinary : {0u, 1024u, 8192u}) run(tables, ordinary);
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL " << e.what() << '\n';
        return 1;
    }
}
