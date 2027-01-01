#include "test_assert.hpp"
#include <mdbx_containers/KeyValueTable.hpp>

#include <array>
#include <iostream>
#include <set>

namespace {

namespace format = mdbxc::detail::storage_v1;
using format::Comparison;
using format::Descriptor;
using mdbxc::MappedBytes;

MappedBytes view(const Descriptor& bytes) {
    return {bytes.data(), bytes.size()};
}

template<class K, class V>
Descriptor describe() {
    Descriptor bytes;
    const bool ok = format::make<K, V>(bytes);
    MDBXC_TEST_ASSERT(ok && format::valid(view(bytes)));
    return bytes;
}

template<class K, class V>
void unsupported() {
    Descriptor target;
    target.fill(0xa5);
    const auto before = target;
    const bool ok = format::make<K, V>(target);
    MDBXC_TEST_ASSERT(!ok && target == before);
}

// Independent examples from the proposal. Native fields on the test host
// may differ from the little-endian fixture; canonical fields never change.
template<class K, class V>
void golden(Descriptor expected) {
    MDBXC_TEST_ASSERT(format::valid(view(expected)));
    const std::uint32_t one = 1;
    if (*reinterpret_cast<const unsigned char*>(&one) != 1) {
        if (expected[12] == 1) expected[12] = 2;
        if (expected[18] == 1) expected[18] = 2;
    }
    const auto actual = describe<K, V>();
    MDBXC_TEST_ASSERT(expected == actual);
    MDBXC_TEST_ASSERT(format::compare(view(actual), view(expected)) == Comparison::Equal);
}

void examples() {
    golden<std::uint8_t, std::uint32_t>({{77,88,70,68, 1,1,1,2, 1,1,8,4,1,0, 1,1,32,4,1,0}});
    golden<std::int16_t, std::string>({{77,88,70,68, 1,1,1,2, 2,1,16,4,1,1, 6,1,0,0,0,0}});
    golden<float, double>({{77,88,70,68, 1,1,1,2, 5,1,32,4,1,2, 5,1,64,8,1,0}});
    golden<bool, std::int8_t>({{77,88,70,68, 1,1,1,2, 3,1,1,4,1,0, 2,1,8,1,0,0}});
    golden<std::string, std::string>({{77,88,70,68, 1,1,0,1, 6,1,0,0,0,0, 6,1,0,0,0,0}});

    const Descriptor llp64 = {{77,88,70,68, 1,1,1,2, 2,1,32,8,1,1, 2,1,32,4,1,0}};
    const Descriptor lp64  = {{77,88,70,68, 1,1,1,2, 2,1,64,8,1,1, 2,1,64,8,1,0}};
    MDBXC_TEST_ASSERT(format::compare(view(llp64), view(lp64)) == Comparison::Different);
    golden<long, long>(sizeof(long) == 4 ? llp64 : lp64);
    const Descriptor w16 = {{77,88,70,68, 1,1,1,2, 4,1,16,4,1,0, 1,1,8,1,0,0}};
    const Descriptor w32 = {{77,88,70,68, 1,1,1,2, 4,1,32,4,1,0, 1,1,8,1,0,0}};
    golden<wchar_t, std::uint8_t>(sizeof(wchar_t) == 2 ? w16 : w32);
    golden<char16_t, std::uint8_t>(w16);
    golden<char32_t, std::uint8_t>(w32);
    golden<char, unsigned char>({{77,88,70,68, 1,1,1,2, 4,1,8,4,1,0, 1,1,8,1,0,0}});
    const Descriptor wide = {{77,88,70,68, 1,1,0,1, 2,1,128,16,2,1, 6,1,0,0,0,0}};
    MDBXC_TEST_ASSERT(format::valid(view(wide)));
#if defined(__SIZEOF_INT128__)
    golden<__int128, std::string>(wide);
    golden<unsigned __int128, std::uint32_t>({{77,88,70,68, 1,1,0,1, 1,1,128,16,2,0, 1,1,32,4,1,0}});
    unsupported<int, __int128>();
#endif
}

// Independent wire grammar. Cross both native orders, deduplicating
// the nine combinations with no native fields. A one-byte mutation can
// change to another legal format; it must never silently compare equal.
void canonical_domain() {
    using Field = std::array<unsigned char, 6>;
    std::set<Descriptor> legal;
    for (const auto order : std::array<unsigned char, 2>{{1, 2}}) {
        const Field keys[] = {
            {{1,1,8,4,order,0}},   {{1,1,16,4,order,0}},  {{1,1,32,4,order,0}},
            {{1,1,32,8,order,0}},  {{1,1,64,8,order,0}},  {{1,1,128,16,2,0}},
            {{2,1,8,4,order,1}},   {{2,1,16,4,order,1}},  {{2,1,32,4,order,1}},
            {{2,1,32,8,order,1}},  {{2,1,64,8,order,1}},  {{2,1,128,16,2,1}},
            {{3,1,1,4,order,0}},   {{4,1,8,4,order,0}},   {{4,1,16,4,order,0}},
            {{4,1,32,4,order,0}},  {{5,1,32,4,order,2}},  {{5,1,64,8,order,2}},
            {{6,1,0,0,0,0}}
        };
        const Field values[] = {
            {{1,1,8,1,0,0}},      {{1,1,16,2,order,0}},  {{1,1,32,4,order,0}},
            {{1,1,64,8,order,0}}, {{2,1,8,1,0,0}},       {{2,1,16,2,order,0}},
            {{2,1,32,4,order,0}}, {{2,1,64,8,order,0}},  {{5,1,32,4,order,0}},
            {{5,1,64,8,order,0}}, {{6,1,0,0,0,0}}
        };
        for (const auto& k : keys) {
            for (const auto& v : values) {
                Descriptor row = {{77,88,70,68, 1,1,1,2}};
                if (k[3] == 0 || k[3] == 16) {
                    row[6] = 0;
                    row[7] = 1;
                }
                std::copy(k.begin(), k.end(), row.begin() + 8);
                std::copy(v.begin(), v.end(), row.begin() + 14);
                legal.insert(row);
                // A singleton stores only key zero of the uint32_t domain.
                // Both native orders and both possible key widths are distinct.
                if (k[0] == 1 && k[2] == 32) {
                    row[5] = 2;
                    legal.insert(row);
                }
            }
        }
    }
    MDBXC_TEST_ASSERT(legal.size() == 409 + 2 * 2 * 11);
    for (const auto& row : legal) {
        MDBXC_TEST_ASSERT(format::valid(view(row)));
        for (std::size_t i = 0; i != row.size(); ++i) {
            Descriptor altered = row;
            for (unsigned byte = 0; byte <= 255; ++byte) {
                if (row[i] == byte) continue;
                altered[i] = static_cast<unsigned char>(byte);
                const auto expected = legal.count(altered) ? Comparison::Different : Comparison::Invalid;
                MDBXC_TEST_ASSERT(format::compare(view(row), view(altered)) == expected);
            }
        }
    }
}

void malformed() {
    const auto reference = describe<std::int16_t, std::uint32_t>();
    const auto span = view(reference);
    MDBXC_TEST_ASSERT(!format::valid({nullptr, 20}));
    for (std::size_t n = 0; n != 20; ++n) {
        MDBXC_TEST_ASSERT(!format::valid({span.data, n}));
    }
    alignas(8) unsigned char storage[21] = {};
    std::memcpy(storage + 1, span.data, span.size);
    MDBXC_TEST_ASSERT(format::valid({storage + 1, 20}));
    std::memcpy(storage, span.data, span.size);
    MDBXC_TEST_ASSERT(!format::valid({storage, 21}));
    for (std::size_t i = 0; i != reference.size(); ++i) {
        auto wrong = reference;
        wrong[i] = 0xff;
        MDBXC_TEST_ASSERT(format::compare(span, view(wrong)) == Comparison::Invalid);
        MDBXC_TEST_ASSERT(format::compare(view(wrong), view(wrong)) == Comparison::Invalid);
    }

    auto foreign = reference;
    foreign[12] = 3 - foreign[12];
    MDBXC_TEST_ASSERT(!format::valid(view(foreign)));
    foreign[18] = foreign[12];
    MDBXC_TEST_ASSERT(format::compare(view(foreign), span) == Comparison::Different);
    auto reject = [](Descriptor bytes, std::size_t offset, unsigned char value) {
        bytes[offset] = value;
        MDBXC_TEST_ASSERT(!format::valid(view(bytes)));
    };
    reject(reference, 6, 0);   // wrong flags
    reject(reference, 7, 1);   // wrong comparator
    reject(reference, 11, 8);  // 16-bit integers never use eight-byte storage
    reject(reference, 13, 0);  // signed rank without bias
    reject(reference, 16, 16); // value domain disagrees with width
    reject(reference, 19, 1);  // signed bias on value
    reject(describe<bool, signed char>(), 10, 8);
    reject(describe<char, unsigned char>(), 18, 1);
    reject(describe<double, float>(), 13, 1);
    reject(describe<std::string, std::string>(), 11, 4);
    reject(describe<std::string, std::string>(), 18, 2);
    reject({{77,88,70,68, 1,1,0,1, 2,1,128,16,2,1, 1,1,32,4,1,0}}, 12, 1);
}

template<class K, class V>
void check_bytes(const K& key, const V& value) {
    const auto description = describe<K, V>();
    const bool integer = mdbxc::get_mdbx_flags<K>() == MDBX_INTEGERKEY;
    MDBXC_TEST_ASSERT(description[6] == (integer ? 1 : 0));
    MDBXC_TEST_ASSERT(description[7] == (integer ? 2 : 1));
    mdbxc::SerializeScratch a, b, c;
    const auto safe = mdbxc::serialize_key<true>(key, a);
    const auto fast = mdbxc::serialize_key<false>(key, b);
    const auto serialized = mdbxc::serialize_value(value, c);
    MDBXC_TEST_ASSERT(safe.iov_len == fast.iov_len);
    MDBXC_TEST_ASSERT(std::memcmp(safe.iov_base, fast.iov_base, fast.iov_len) == 0);
    MDBXC_TEST_ASSERT(description[11] == safe.iov_len);
    MDBXC_TEST_ASSERT(description[17] == serialized.iov_len);
    MDBXC_TEST_ASSERT(std::memcmp(&value, serialized.iov_base, sizeof(V)) == 0);
    MDBXC_TEST_ASSERT(mdbxc::deserialize_key<K>(safe) == key);
}

template<class T>
void extremes() {
    check_bytes((std::numeric_limits<T>::min)(), std::int16_t(-7));
    check_bytes((std::numeric_limits<T>::max)(), std::uint32_t(2));
}

void actual_codecs() {
    extremes<bool>();
    extremes<char>();
    extremes<signed char>();
    extremes<unsigned char>();
    extremes<wchar_t>();
    extremes<char16_t>();
    extremes<char32_t>();
    extremes<short>();
    extremes<unsigned short>();
    extremes<int>();
    extremes<unsigned int>();
    extremes<long>();
    extremes<unsigned long>();
    extremes<long long>();
    extremes<unsigned long long>();
#if defined(__SIZEOF_INT128__)
    extremes<__int128>();
    extremes<unsigned __int128>();
#endif
    check_bytes(-0.0f, -0.0);
    check_bytes(0.0f, std::numeric_limits<float>::quiet_NaN());
    check_bytes(std::numeric_limits<double>::denorm_min(), 1u);
    check_bytes(-std::numeric_limits<float>::infinity(), 2u);
    check_bytes(std::numeric_limits<double>::infinity(), 3u);

    // Same physical zero, different legal domains. Round-tripping rows
    // or checking flags is not a substitute for descriptor comparison.
    mdbxc::SerializeScratch a, b;
    const auto signed_min = mdbxc::serialize_key((std::numeric_limits<std::int32_t>::min)(), a);
    const auto zero = mdbxc::serialize_key(std::uint32_t(0), b);
    MDBXC_TEST_ASSERT(signed_min.iov_len == 4 && zero.iov_len == 4);
    MDBXC_TEST_ASSERT(std::memcmp(signed_min.iov_base, zero.iov_base, 4) == 0);
    const auto left = describe<std::int32_t, std::string>();
    const auto right = describe<std::uint32_t, std::string>();
    MDBXC_TEST_ASSERT(format::compare(view(left), view(right)) == Comparison::Different);

    const std::string embedded("k\0v", 3);
    const auto key = mdbxc::serialize_key(embedded, a);
    const auto value = mdbxc::serialize_value(embedded, b);
    MDBXC_TEST_ASSERT(key.iov_len == 3 && value.iov_len == 3);
    MDBXC_TEST_ASSERT(std::memcmp(key.iov_base, value.iov_base, 3) == 0);
}

void outside_scope() {
    enum class Category : int { One = 1 };
    unsupported<Category, int>();
    unsupported<long double, int>();
    unsupported<std::vector<signed char>, int>();
    unsupported<float, bool>();
    unsupported<bool, char>();
    unsupported<std::string, std::vector<int>>();
    unsupported<double, wchar_t>();
    unsupported<int, Category>();
    unsupported<const char, int>();

    mdbxc::Config config;
    config.pathname = "no-format-required.mdbx";
    mdbxc::KeyValueTable<std::string, std::vector<int>> table(config, "unchanged");
    const std::vector<int> data = {3, 5};
    MDBXC_TEST_ASSERT(table.insert("key", data));
    MDBXC_TEST_ASSERT(table.at("key") == data);
}

template<class Octet>
void octet_roundtrip() {
    using Vector = std::vector<Octet>;
    const unsigned char bytes[] = {0, 0x7f, 0x80, 0xff};
    for (std::size_t n = 0; n <= sizeof(bytes); ++n) {
        Vector payload(n);
        if (n) std::memcpy(payload.data(), bytes, n);
        mdbxc::SerializeScratch a, b, c;
        const auto key = mdbxc::serialize_key<true>(payload, a);
        const auto fast = mdbxc::serialize_key<false>(payload, b);
        const auto value = mdbxc::serialize_value(payload, c);
        for (const auto& encoded : {key, fast, value}) {
            MDBXC_TEST_ASSERT(encoded.iov_len == n);
            MDBXC_TEST_ASSERT(!n || std::memcmp(encoded.iov_base, bytes, n) == 0);
            MDBXC_TEST_ASSERT(mdbxc::deserialize_key<Vector>(encoded) == payload);
            MDBXC_TEST_ASSERT(mdbxc::deserialize_value<Vector>(encoded) == payload);
        }
    }
}

void octet_profiles() {
    using Bytes = std::vector<std::uint8_t>;
    octet_roundtrip<char>();
    octet_roundtrip<unsigned char>();
    octet_roundtrip<std::uint8_t>();
    const auto octets = describe<std::string, std::string>();
    MDBXC_TEST_ASSERT((describe<Bytes, Bytes>() == octets));
    MDBXC_TEST_ASSERT((describe<std::vector<char>, std::vector<unsigned char>>() == octets));
#if __cplusplus >= 201703L
    octet_roundtrip<std::byte>();
    MDBXC_TEST_ASSERT((describe<std::vector<std::byte>, std::vector<std::byte>>() == octets));
#endif
    format::MapFormat singleton;
    MDBXC_TEST_ASSERT(format::describe_singleton<Bytes>(singleton));
    auto physical = describe<std::uint32_t, Bytes>();
    MDBXC_TEST_ASSERT(format::compare(view(physical), view(singleton.physical)) == Comparison::Different);
    physical[5] = 2;
    MDBXC_TEST_ASSERT(physical == singleton.physical);
}

} // namespace

int main() {
    try {
        examples();
        octet_profiles();
        canonical_domain();
        malformed();
        actual_codecs();
        outside_scope();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
