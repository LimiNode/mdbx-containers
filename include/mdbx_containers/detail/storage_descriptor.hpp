#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_STORAGE_DESCRIPTOR_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_STORAGE_DESCRIPTOR_HPP_INCLUDED

/// \file storage_descriptor.hpp
/// \brief Internal MXFD v1 for maps and singletons. Never infers a format from rows.

#include <climits>
#include <limits>

namespace mdbxc {
namespace detail {
namespace storage_v1 {

    using Byte = unsigned char;
    using Descriptor = std::array<Byte, 20>;
    enum class Comparison { Invalid, Different, Equal };

    // The byte offsets, not any C++ struct layout, define the representation.
    enum Header { Version = 4, Kind, Flags, Comparator, Key = 8, Value = 14 };
    enum : Byte { MapKind = 1, SingletonKind = 2 };
    enum Field { Codec, Revision, Bits, Width, Order, Transform };
    enum : Byte { Unsigned = 1, Signed, Boolean, CodeUnit, Floating, Octets };
    enum ByteOrder : Byte { NoOrder = 0, Little, Big };
    enum : Byte { Direct = 0, SignedBias, FloatRank };
    enum : Byte { DefaultFlags = 0, IntegerFlags = 1 };
    enum : Byte { Bytewise = 1, NativeUnsigned = 2 };

    inline bool native_order(Byte order) noexcept {
        return order == Little || order == Big;
    }

    // Validate foreign formats as written. Only native-order fields constrain
    // each other; the canonical big-endian wide key is independent of the host.
    inline bool valid_field(const Byte* field, bool key, Byte& host) noexcept {
        const Byte codec = field[Codec], bits = field[Bits], width = field[Width];
        const Byte order = field[Order], transform = field[Transform];
        if (field[Revision] != 1) return false;
        if (codec == Octets)
            return !bits && !width && order == NoOrder && transform == Direct;
        if (codec == Unsigned || codec == Signed) {
            if (transform != (key && codec == Signed ? SignedBias : Direct)) return false;
            if (key && bits == 128) return width == 16 && order == Big;
            if (bits != 8 && bits != 16 && bits != 32 && bits != 64) return false;
            if (key) {
                if (!((width == 4 && bits <= 32) || (width == 8 && bits >= 32))) return false;
            } else {
                if (width != bits / 8) return false;
                if (bits == 8) return order == NoOrder;
            }
        } else if (codec == Boolean || codec == CodeUnit) {
            if (!key || width != 4 || transform != Direct) return false;
            if (codec == Boolean ? bits != 1 : (bits != 8 && bits != 16 && bits != 32)) return false;
        } else if (codec == Floating) {
            if ((bits != 32 && bits != 64) || width != bits / 8 ||
                transform != (key ? FloatRank : Direct)) return false;
        } else {
            return false;
        }
        if (!native_order(order) || (host && order != host)) return false;
        host = order;
        return true;
    }

    inline bool valid(MappedBytes input) noexcept {
        const auto* data = input.data;
        if (!data || input.size != Descriptor{}.size() || std::memcmp(data, "MXFD", 4) != 0 ||
            data[Version] != 1 || (data[Kind] != MapKind && data[Kind] != SingletonKind)) return false;
        if (data[Kind] == SingletonKind &&
            (data[Key + Codec] != Unsigned || data[Key + Bits] != 32)) return false;
        Byte host = NoOrder;
        if (!valid_field(data + Key, true, host) || !valid_field(data + Value, false, host)) return false;
        const bool integer = data[Key + Codec] != Octets && data[Key + Bits] != 128;
        return data[Flags] == (integer ? IntegerFlags : DefaultFlags) &&
               data[Comparator] == (integer ? NativeUnsigned : Bytewise);
    }

    inline Comparison compare(MappedBytes left, MappedBytes right) noexcept {
        if (!valid(left) || !valid(right)) return Comparison::Invalid;
        return std::memcmp(left.data, right.data, left.size) == 0 ? Comparison::Equal : Comparison::Different;
    }

    inline ByteOrder host_order() noexcept {
        const std::uint64_t sample = 0x0102030405060708ULL;
        const Byte little[] = {8, 7, 6, 5, 4, 3, 2, 1};
        const Byte big[] = {1, 2, 3, 4, 5, 6, 7, 8};
        if (std::memcmp(&sample, little, sizeof sample) == 0) return Little;
        if (std::memcmp(&sample, big, sizeof sample) == 0) return Big;
        return NoOrder;
    }

    template<class T>
    inline typename std::enable_if<is_key_integral<T>::value, bool>::type
    describe(Byte* field, bool key) noexcept {
        using Limits = std::numeric_limits<T>;
        const bool code_unit = is_key_character_code_unit<T>::value;
        const bool boolean = std::is_same<T, bool>::value;
        const bool negative = is_key_signed_integral<T>::value;
        if (!key && (boolean || code_unit || sizeof(T) > 8)) return false;
        if (!boolean && (sizeof(T) > 16 || Limits::digits + (negative ? 1 : 0) != sizeof(T) * CHAR_BIT ||
                         (negative && (Limits::min)() + (Limits::max)() != T(-1)))) return false;
        field[Codec] = boolean ? Boolean : code_unit ? CodeUnit : negative ? Signed : Unsigned;
        field[Revision] = 1;
        field[Bits] = boolean ? 1 : sizeof(T) * CHAR_BIT;
        field[Width] = key ? mdbx_integer_key_storage_size<T>::value : sizeof(T);
        field[Order] = field[Width] == 1 ? NoOrder : field[Bits] == 128 ? Big : host_order();
        field[Transform] = key && negative && !code_unit ? SignedBias : Direct;
        return true;
    }

    template<class T>
    inline typename std::enable_if<std::is_same<T, float>::value || std::is_same<T, double>::value, bool>::type
    describe(Byte* field, bool key) noexcept {
        const bool single = std::is_same<T, float>::value;
        using UInt = typename std::conditional<std::is_same<T, float>::value, std::uint32_t, std::uint64_t>::type;
        if (!std::numeric_limits<T>::is_iec559 || sizeof(T) != sizeof(UInt)) return false;
        const T one = T(1);
        const UInt expected = single ? UInt(0x3f800000) : UInt(0x3ff0000000000000ULL);
        if (std::memcmp(&one, &expected, sizeof one) != 0) return false;
        field[Codec] = Floating;
        field[Revision] = 1;
        field[Bits] = sizeof(T) * CHAR_BIT;
        field[Width] = sizeof(T);
        field[Order] = host_order();
        field[Transform] = key ? FloatRank : Direct;
        return true;
    }

    template<class T>
    inline typename std::enable_if<!is_key_integral<T>::value && !std::is_same<T, float>::value &&
                                   !std::is_same<T, double>::value, bool>::type
    describe(Byte* field, bool) noexcept {
        if (!std::is_same<T, std::string>::value && !is_key_byte_vector<T>::value) return false;
        field[Codec] = Octets;
        field[Revision] = 1;
        return true; // Other fields are zero in the candidate.
    }

    // Describe the expected representation only. No DBI access, no fallback
    // for unsupported codecs, no change to the caller's output on failure.
    template<class K, class V>
    inline bool make(Descriptor& out) noexcept {
        if (CHAR_BIT != 8 || std::is_const<K>::value || std::is_volatile<K>::value ||
            std::is_const<V>::value || std::is_volatile<V>::value) return false;
        Descriptor bytes = {{'M', 'X', 'F', 'D', 1, MapKind}};
        if (!describe<K>(bytes.data() + Key, true) || !describe<V>(bytes.data() + Value, false)) return false;
        const auto flags = get_mdbx_flags<K>();
        if (flags != MDBX_DB_DEFAULTS && flags != MDBX_INTEGERKEY) return false;
        const bool integer = flags == MDBX_INTEGERKEY;
        bytes[Flags] = integer ? IntegerFlags : DefaultFlags;
        bytes[Comparator] = integer ? NativeUnsigned : Bytewise;
        if (!valid({bytes.data(), bytes.size()})) return false;
        out = bytes;
        return true;
    }

} // namespace storage_v1
} // namespace detail
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_STORAGE_DESCRIPTOR_HPP_INCLUDED
