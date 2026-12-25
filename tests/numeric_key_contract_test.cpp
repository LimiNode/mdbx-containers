#include "test_assert.hpp"
#include "support/numeric_keys.hpp"
#include <mdbx_containers/KeyValueTable.hpp>

#include <algorithm>
#include <cstring>
#include <iostream>
#include <type_traits>

namespace {

using Bytes = std::vector<std::uint8_t>;

template<typename T>
Bytes native(T rank) {
    Bytes out(sizeof(T));
    std::memcpy(out.data(), &rank, sizeof(T));
    return out;
}

// Independent reference: public libmdbx ranks for ordinary numbers,
// unsigned code units for characters, big-endian bytes for wide integers.
template<typename T>
Bytes reference(T key) {
    if (std::is_same<T, long>::value || std::is_same<T, unsigned long>::value || sizeof(T) == 8) {
        return native(std::is_signed<T>::value
            ? mdbx_key_from_int64(static_cast<std::int64_t>(key))
            : static_cast<std::uint64_t>(key));
    }
    return native(std::is_signed<T>::value
        ? mdbx_key_from_int32(static_cast<std::int32_t>(key))
        : static_cast<std::uint32_t>(key));
}

Bytes reference(char key) {
    return native<std::uint32_t>(static_cast<unsigned char>(key));
}

Bytes reference(wchar_t key) {
    return native<std::uint32_t>(static_cast<std::make_unsigned<wchar_t>::type>(key));
}

Bytes reference(float key) { return native(mdbx_key_from_float(key)); }
Bytes reference(double key) { return native(mdbx_key_from_double(key)); }

#if defined(__SIZEOF_INT128__)
Bytes reference(unsigned __int128 key) {
    Bytes bytes(16);
    for (unsigned i = 0; i < 16; ++i) {
        bytes[i] = static_cast<std::uint8_t>(key >> (8u * (15u - i)));
    }
    return bytes;
}

Bytes reference(__int128 key) {
    Bytes bytes = reference(static_cast<unsigned __int128>(key));
    bytes.front() ^= 0x80u;
    return bytes;
}
#endif

template<typename T>
void check_encoding(T key) {
    const auto expected = reference(key);
    mdbxc::SerializeScratch scratch;
    const auto raw = mdbxc::serialize_key(key, scratch);
    MDBXC_TEST_ASSERT(raw.iov_len == expected.size());
    MDBXC_TEST_ASSERT(std::memcmp(raw.iov_base, expected.data(), expected.size()) == 0);
    MDBXC_TEST_ASSERT(mdbxc::deserialize_key<T>(raw) == key);
    if (sizeof(T) <= 8) {
        MDBXC_TEST_ASSERT(reinterpret_cast<std::uintptr_t>(raw.iov_base) % raw.iov_len == 0);
    }
    const auto fast = mdbxc::serialize_key<false>(key, scratch);
    MDBXC_TEST_ASSERT(fast.iov_len == expected.size());
    MDBXC_TEST_ASSERT(std::memcmp(fast.iov_base, expected.data(), expected.size()) == 0);
}

template<typename T>
void exhaustive() {
    std::uint32_t previous = 0;
    const int first = (std::numeric_limits<T>::min)();
    const int last = (std::numeric_limits<T>::max)();
    for (int i = first; i <= last; ++i) {
        const auto key = static_cast<T>(i);
        check_encoding(key);
        mdbxc::SerializeScratch scratch;
        const auto raw = mdbxc::serialize_key(key, scratch);
        std::uint32_t rank;
        std::memcpy(&rank, raw.iov_base, sizeof(rank));
        MDBXC_TEST_ASSERT(i == first || rank == previous + 1);
        previous = rank;
    }
}

struct Write {
    std::shared_ptr<mdbxc::Connection> conn;

    template<typename T>
    void operator()(const char* name, const std::vector<T>& keys) {
        mdbxc::KeyValueTable<T, unsigned> rows(conn, name);
        auto txn = conn->transaction();
        for (std::size_t n = keys.size(); n > 0; --n) {
            const T key = keys[n - 1];
            check_encoding(key);
            MDBXC_TEST_ASSERT(rows.insert(key, static_cast<unsigned>(n), txn));
        }
        txn.commit();
    }
};

struct Read {
    std::shared_ptr<mdbxc::Connection> conn;

    template<typename T>
    void operator()(const char* name, const std::vector<T>& keys) {
        mdbxc::KeyValueTable<T, unsigned> rows(conn, name, MDBX_DB_DEFAULTS);
        MDBXC_TEST_ASSERT(rows.dbi_flags() == (sizeof(T) <= 8 ? MDBX_INTEGERKEY : MDBX_DB_DEFAULTS));
        auto txn = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
        auto forward = rows.template range<std::vector>(keys.front(), keys.back(), txn);
        MDBXC_TEST_ASSERT(forward.size() == keys.size());
        for (std::size_t i = 0; i < keys.size(); ++i) {
            const T key = keys[i];
            MDBXC_TEST_ASSERT(forward[i].first == key && forward[i].second == i + 1);
            MDBXC_TEST_ASSERT(rows.at(key, txn) == i + 1);
            auto lower = rows.lower_bound(key, txn);
            auto upper = rows.upper_bound(key, txn);
#if __cplusplus >= 201703L
            MDBXC_TEST_ASSERT(lower && *lower == forward[i]);
            MDBXC_TEST_ASSERT(upper.has_value() == (i + 1 < keys.size()));
            if (upper) MDBXC_TEST_ASSERT(*upper == forward[i + 1]);
#else
            MDBXC_TEST_ASSERT(lower.first && lower.second == forward[i]);
            MDBXC_TEST_ASSERT(upper.first == (i + 1 < keys.size()));
            if (upper.first) MDBXC_TEST_ASSERT(upper.second == forward[i + 1]);
#endif
        }
        std::reverse(forward.begin(), forward.end());
        MDBXC_TEST_ASSERT(rows.range_reverse(keys.front(), keys.back(), txn) == forward);
    }
};

} // namespace

int main() {
    try {
        exhaustive<std::int8_t>();
        exhaustive<std::uint8_t>();
        exhaustive<std::int16_t>();
        exhaustive<std::uint16_t>();
        mdbxc::Config config;
        config.pathname = "numeric-keys.mdbx";
        config.max_dbs = 32;
        {
            Write write{mdbxc::Connection::create(config)};
            numeric_keys::for_each_type(write);
        }
        config.read_only = true;
        Read read{mdbxc::Connection::create(config)};
        numeric_keys::for_each_type(read);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
