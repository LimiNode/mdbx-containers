#pragma once
#ifndef MDBX_CONTAINERS_HEADER_TESTS_SUPPORT_NUMERIC_KEYS_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_TESTS_SUPPORT_NUMERIC_KEYS_HPP_INCLUDED

#include <cstdint>
#include <limits>
#include <vector>

namespace numeric_keys {

// Input order is the expected MDBX order, not std::less<char/wchar_t>.
// Keep ranges small here: the scalar tests separately enumerate narrow domains.
template<class T>
std::vector<T> signed_keys() {
    std::vector<T> keys{(std::numeric_limits<T>::min)(), T(-1), T(0), T(1)};
    if (sizeof(T) > 1) keys.push_back(T(256));
    keys.push_back((std::numeric_limits<T>::max)());
    return keys;
}

template<class T>
std::vector<T> unsigned_keys() {
    std::vector<T> keys{T(0), T(1), T(0x80)};
    if (sizeof(T) > 1) keys.push_back(T(256));
    keys.push_back((std::numeric_limits<T>::max)());
    return keys;
}

template<class T>
std::vector<T> floating_keys() {
    using Limits = std::numeric_limits<T>;
    return {-Limits::infinity(), -(Limits::max)(), T(-1), -(Limits::min)(),
            -Limits::denorm_min(), T(0), Limits::denorm_min(), (Limits::min)(),
            T(1), (Limits::max)(), Limits::infinity()};
}

// One visitor per phase; use distinct DBIs even where the ABI aliases types.
template<class Visitor>
void for_each_type(Visitor& visit) {
    visit("bool", std::vector<bool>{false, true});
    visit("i8", signed_keys<std::int8_t>());
    visit("u8", unsigned_keys<std::uint8_t>());
    visit("i16", signed_keys<std::int16_t>());
    visit("u16", unsigned_keys<std::uint16_t>());
    visit("i32", signed_keys<std::int32_t>());
    visit("u32", unsigned_keys<std::uint32_t>());
    visit("i64", signed_keys<std::int64_t>());
    visit("u64", unsigned_keys<std::uint64_t>());
    visit("char", std::vector<char>{0, 1, static_cast<char>(0x80), static_cast<char>(0xff)});
    visit("schar", signed_keys<signed char>());
    visit("uchar", unsigned_keys<unsigned char>());
    visit("wchar", std::vector<wchar_t>{0, 1, 256, static_cast<wchar_t>(0x8000),
                                        static_cast<wchar_t>(-1)});
    visit("char16", unsigned_keys<char16_t>());
    visit("char32", unsigned_keys<char32_t>());
    visit("long", signed_keys<long>());
    visit("ulong", unsigned_keys<unsigned long>());
    visit("llong", signed_keys<long long>());
    visit("ullong", unsigned_keys<unsigned long long>());
    visit("float", floating_keys<float>());
    visit("double", floating_keys<double>());
#if defined(__SIZEOF_INT128__)
    visit("i128", signed_keys<__int128>());
    visit("u128", unsigned_keys<unsigned __int128>());
#endif
}

} // namespace numeric_keys
#endif // MDBX_CONTAINERS_HEADER_TESTS_SUPPORT_NUMERIC_KEYS_HPP_INCLUDED
