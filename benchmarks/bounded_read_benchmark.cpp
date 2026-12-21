/// \file bounded_read_benchmark.cpp
/// \brief Warm single-snapshot read comparison. Native paths are benchmark controls only.
#include <mdbx_containers/KeyValueTable.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <numeric>
#include <random>
#include <string>
#include <vector>

namespace {

struct Allocations {
    std::size_t count = 0;
    std::size_t bytes = 0;
};
Allocations* volatile sampled = nullptr;

void* allocate(std::size_t size) {
    void* ptr = std::malloc(size ? size : 1);
    if (!ptr) throw std::bad_alloc();
    if (sampled) {
        ++sampled->count;
        sampled->bytes += size;
    }
    return ptr;
}

void require(bool ok) {
    if (!ok) throw std::runtime_error("bounded read benchmark control mismatch");
}

const std::size_t rows = 1024;
using Key = std::uint32_t;
using Payload = std::vector<std::uint8_t>;
using Table = mdbxc::KeyValueTable<Key, Payload>;
using Status = mdbxc::ReadStatus;
using Bytes = mdbxc::MappedBytes;

std::uint64_t sample(const void* ptr, std::size_t size, Key k) {
    const unsigned char* data = static_cast<const unsigned char*>(ptr);
    return (k + 1u) * (data[0] + 257u * data[size - 1]) + size;
}

template<class Work>
std::uint64_t measure(const char* label, std::size_t size, bool owning, Work work,
                      std::size_t count = rows) {
    using Clock = std::chrono::steady_clock;
    const auto expected = work();
    std::array<double, 31> samples;
    for (double& elapsed : samples) {
        const auto start = Clock::now();
        const auto actual = work();
        const auto end = Clock::now();
        require(actual == expected);
        elapsed = std::chrono::duration<double, std::nano>(end - start).count() / count;
    }
    std::sort(samples.begin(), samples.end());
    Allocations stats;
    sampled = &stats;
    const auto actual = work();
    sampled = nullptr;
    require(actual == expected);
    const auto payload = owning ? size * count : 0;
    if (owning) require(stats.count >= count && stats.bytes >= payload);
    std::printf("%d,%zu,%s,%zu,%.2f,%.2f,%.0f,%zu,%zu,%zu,%zu,%llu\n",
                MDBXC_SYNC_ENABLED, size, label, count, samples[15], samples[29], 1e9 / samples[15],
                stats.count, stats.bytes, payload, payload, static_cast<unsigned long long>(actual));
    return expected;
}

#if MDBXC_SYNC_ENABLED
struct RejectCapture : mdbxc::sync::FullChangeSyncCaptureSink {
    void record_change_op(MDBX_txn*, const mdbxc::sync::ChangeOp&) override {
        throw std::logic_error("unexpected change on read");
    }
    void flush_in_txn(MDBX_txn*) override { throw std::logic_error("unexpected flush on read"); }
};
#endif

void compare(std::size_t size) {
    mdbxc::Config cfg;
    cfg.pathname = "bounded-" + std::to_string(size) + ".mdbx";
    cfg.size_upper = 256 * 1024 * 1024;
#if MDBXC_SYNC_ENABLED
    RejectCapture sink;
#endif
    const auto conn = mdbxc::Connection::create(cfg);
    Table table(conn, "bench");
    {
        auto write = conn->transaction();
        require(table.empty(write)); // Require a fresh benchmark directory.
        Payload value(size, 'a');
        for (Key key = 0; key < rows; ++key) {
            value[0] = static_cast<std::uint8_t>(key);
            value[size - 1] = static_cast<std::uint8_t>(key >> 4);
            table.insert(key, value, write);
        }
        write.commit();
    }
#if MDBXC_SYNC_ENABLED
    conn->attach_sync_capture(&sink);
#endif
    auto txn = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
    MDBX_dbi dbi;
    mdbxc::check_mdbx(mdbx_dbi_open(txn.handle(), "bench", MDBX_INTEGERKEY, &dbi), "Control DBI");
    std::array<Key, rows> keys;
    std::iota(keys.begin(), keys.end(), 0);
    std::shuffle(keys.begin(), keys.end(), std::mt19937(338));
    mdbxc::ReadLimits limits;
    limits.max_records = rows;
    limits.max_bytes = (size + sizeof(Key)) * rows;
    limits.max_value_bytes = size;
    const auto native_point = [&keys, &txn, dbi](std::size_t count) {
        std::uint64_t total = 0;
        for (std::size_t i = 0; i < count; ++i) {
            Key key = keys[i];
            MDBX_val k{&key, sizeof(key)}, v;
            mdbxc::check_mdbx(mdbx_get(txn.handle(), dbi, &k, &v), "Control point read");
            total += sample(v.iov_base, v.iov_len, key);
        }
        return total;
    };
    const auto find = [&keys, &table, &txn](std::size_t count) {
        std::uint64_t total = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const Key key = keys[i];
            const auto result = table.find(key, txn);
#if __cplusplus >= 201703L
            require(result.has_value());
            const auto& v = *result;
#else
            require(result.first);
            const auto& v = result.second;
#endif
            total += sample(v.data(), v.size(), key);
        }
        return total;
    };
    const auto owning = [&keys, &table, &txn, &limits](std::size_t count) {
        std::uint64_t total = 0;
        mdbxc::ReadBudget budget(limits);
        for (std::size_t i = 0; i < count; ++i) {
            const Key key = keys[i];
            Payload v;
            require(table.find_bounded(key, v, budget, txn) == Status::Complete);
            total += sample(v.data(), v.size(), key);
        }
        require(budget.usage().decoded_bytes == count * limits.max_value_bytes);
        return total;
    };
    const auto borrowed = [&keys, &table, &txn, &limits](std::size_t count) {
        std::uint64_t total = 0;
        mdbxc::ReadBudget budget(limits);
        for (std::size_t i = 0; i < count; ++i) {
            const Key key = keys[i];
            require(table.with_value_view(key, budget, [&total, key](Bytes v) {
                total += sample(v.data, v.size, key);
            }, txn) == Status::Complete);
        }
        require(budget.usage().records == count && budget.usage().decoded_bytes == 0);
        return total;
    };
    std::uint64_t expected = 0;
    for (const std::size_t count : {rows / 8, rows}) {
        expected = measure("native-point", size, false,
                           [&native_point, count]() { return native_point(count); }, count);
        require(expected == measure("find", size, true,
                                    [&find, count]() { return find(count); }, count));
        require(expected == measure("bounded-owning", size, true,
                                    [&owning, count]() { return owning(count); }, count));
        require(expected == measure("bounded-point-view", size, false,
                                    [&borrowed, count]() { return borrowed(count); }, count));
    }
    require(expected == measure("native-range", size, false, [&txn, dbi]() {
        std::uint64_t total = 0;
        mdbxc::detail::MdbxCursorGuard cursor;
        mdbxc::check_mdbx(mdbx_cursor_open(txn.handle(), dbi, cursor.out()), "Control cursor");
        MDBX_val k, v;
        int rc = mdbx_cursor_get(cursor.get(), &k, &v, MDBX_FIRST);
        while (rc == MDBX_SUCCESS) {
            Key key;
            std::memcpy(&key, k.iov_base, sizeof(key));
            total += sample(v.iov_base, v.iov_len, key);
            rc = mdbx_cursor_get(cursor.get(), &k, &v, MDBX_NEXT);
        }
        require(rc == MDBX_NOTFOUND);
        return total;
    }));
    require(expected == measure("typed-range", size, true, [&table, &txn]() {
        std::uint64_t total = 0;
        require(table.for_each_range(0, rows - 1, [&total](Key key, const Payload& value) {
            total += sample(value.data(), value.size(), key);
            return true;
        }, txn));
        return total;
    }));
    require(expected == measure("bounded-range-view", size, false, [&table, &txn, &limits]() {
        std::uint64_t total = 0;
        mdbxc::ReadBudget budget(limits);
        require(table.for_each_range_view(0, rows - 1, budget, [&total](Bytes k, Bytes v) {
            Key key;
            std::memcpy(&key, k.data, sizeof(key));
            total += sample(v.data, v.size, key);
            return true;
        }, txn) == Status::Complete);
        require(budget.usage().records == rows);
        return total;
    }));
    limits.max_value_bytes = size - 1;
    mdbxc::ReadBudget refused(limits);
    Allocations stats;
    Payload out;
    sampled = &stats;
    const auto result = table.find_bounded(0, out, refused, txn);
    sampled = nullptr;
    require(result == Status::LimitExceeded && refused.usage().decoded_records == 0 &&
            stats.bytes < size && out.empty());
    txn.commit();
}

} // namespace

void* operator new(std::size_t n) { return allocate(n); }
void* operator new[](std::size_t n) { return allocate(n); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
#if __cplusplus >= 201402L || defined(_MSC_VER)
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
#endif

int main() {
    std::puts("sync,value_bytes,method,rows,p50_ns_per_row,p95_ns_per_row,rows_per_s,"
              "cpp_allocations,cpp_requested_bytes,owned_value_bytes,decoded_value_bytes,checksum");
    compare(32);
    compare(32768);
}
