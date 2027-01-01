#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_STORAGE_CATALOG_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_STORAGE_CATALOG_HPP_INCLUDED

/// \file storage_catalog.hpp
/// \brief Private MXCT v1 records. All accesses borrow the caller's snapshot.

namespace mdbxc {

    /// \brief Application-owned codec for maps of pre-encoded octet strings or byte vectors.
    /// \tparam High Upper half of the nonzero ID for the entire byte contract, including order.
    /// \tparam Low Lower half of that ID.
    /// \tparam Revision Nonzero revision; change it for any incompatible encoding change.
    /// \note Use a type alias, not inheritance. CV qualifiers do not change the contract.
    /// This declaration neither validates nor converts the supplied bytes.
    template<std::uint64_t High, std::uint64_t Low, std::uint32_t Revision>
    struct EncodedMapOptions final : DefaultTableOptions {
        static_assert((High || Low) && Revision, "A stable nonzero codec ID and revision are required");
    };

namespace detail {
namespace storage_v1 {

    using Lineage = std::array<Byte, 16>;
#   if defined(MDBXC_TEST_INJECT_CATALOG_FAILURE)
    inline std::function<void()>& setup_checkpoint() {
        static thread_local std::function<void()> hook;
        return hook;
    }

    inline int& fail_after_catalog_write() noexcept {
        static thread_local int remaining = 0;
        return remaining;
    }
#   endif
    struct HeaderRecord {
        Lineage lineage{};
        std::uint64_t last = 0;
    };
    struct MapFormat {
        Descriptor physical{};
        std::array<Byte, 24> codec{};
        bool encoded() const noexcept { return codec[0] != 0; }
        bool operator==(const MapFormat& other) const noexcept {
            return physical == other.physical && codec == other.codec;
        }
    };
    struct Association {
        Lineage lineage{};
        std::uint64_t id = 0;
        MapFormat format{};

        bool operator==(const Association& other) const noexcept {
            return lineage == other.lineage && id == other.id && format == other.format;
        }
    };

    inline const char* catalog_name() noexcept { return "_mdbxc_formats"; }

    inline void require(bool condition, const char* message) {
        if (!condition) throw MdbxException(message, MDBX_INCOMPATIBLE);
    }

    inline void write_be(Byte* out, std::uint64_t n, unsigned count) noexcept {
        while (count) {
            out[--count] = static_cast<Byte>(n);
            n >>= 8;
        }
    }

    inline std::uint64_t read_be(const Byte* data, unsigned count) noexcept {
        std::uint64_t n = 0;
        for (unsigned i = 0; i < count; ++i) n = (n << 8) | data[i];
        return n;
    }

    inline std::array<Byte, 29> encode_header(const HeaderRecord& header) {
        require(header.lineage != Lineage{}, "MXCT: zero lineage");
        std::array<Byte, 29> data = {{'M', 'X', 'C', 'T', 1}};
        std::memcpy(data.data() + 5, header.lineage.data(), 16);
        write_be(data.data() + 21, header.last, 8);
        return data;
    }

    inline HeaderRecord decode_header(MappedBytes bytes) {
        require(bytes.data && bytes.size == 29 && std::memcmp(bytes.data, "MXCT", 4) == 0 &&
                bytes.data[4] == 1, "MXCT: invalid catalog header");
        HeaderRecord header;
        std::memcpy(header.lineage.data(), bytes.data + 5, 16);
        require(header.lineage != Lineage{}, "MXCT: zero lineage");
        header.last = read_be(bytes.data + 21, 8);
        return header;
    }

    inline std::uint64_t decode_mapping(MappedBytes bytes, std::uint64_t last) {
        require(bytes.data && bytes.size == 12 && read_be(bytes.data + 8, 4) == 1,
                "MXCT: unsupported mapping or revision");
        const auto id = read_be(bytes.data, 8);
        require(id && id <= last, "MXCT: invalid incarnation");
        return id;
    }

    template<class Options>
    struct MapExpectationImpl {
        static constexpr bool requires_checked = false;
        template<class K, class V>
        static bool describe(MapFormat& out) noexcept {
            return make<K, V>(out.physical);
        }
    };

    template<std::uint64_t High, std::uint64_t Low, std::uint32_t Revision>
    struct MapExpectationImpl<EncodedMapOptions<High, Low, Revision>> {
        static constexpr bool requires_checked = true;
        template<class K, class V>
        static bool describe(MapFormat& out) noexcept {
            if (!(High || Low) || !Revision || !make<K, V>(out.physical) ||
                out.physical[Key + Codec] != Octets || out.physical[Value + Codec] != Octets) return false;
            std::memcpy(out.codec.data(), "MXC\1", 4);
            write_be(out.codec.data() + 4, High, 8);
            write_be(out.codec.data() + 12, Low, 8);
            write_be(out.codec.data() + 20, Revision, 4);
            return true;
        }
    };

    // Both constructors and strict factories must recognize decltype(constexpr_options).
    template<class Options>
    using MapExpectation = MapExpectationImpl<typename std::remove_cv<Options>::type>;

    template<class V>
    inline bool describe_singleton(MapFormat& out) noexcept {
        if (!make<std::uint32_t, V>(out.physical)) return false;
        out.physical[Kind] = SingletonKind;
        return true;
    }

    inline MapFormat decode_revision(MappedBytes bytes, const std::string& name) {
        require(bytes.data && bytes.size >= 24 && bytes.size - 24 >= name.size() &&
                read_be(bytes.data, 4) == name.size() &&
                std::memcmp(bytes.data + 4, name.data(), name.size()) == 0,
                "MXCT: missing or misnamed revision");
        MapFormat format;
        const auto* payload = bytes.data + 4 + name.size();
        const auto extra = bytes.size - 24 - name.size();
        if (extra) {
            require(extra == format.codec.size() && std::memcmp(payload, "MXC\1", 4) == 0 &&
                    (read_be(payload + 4, 8) || read_be(payload + 12, 8)) &&
                    read_be(payload + 20, 4), "MXCT: invalid application codec contract");
            std::memcpy(format.codec.data(), payload, extra);
        }
        std::memcpy(format.physical.data(), payload + extra, format.physical.size());
        require(valid({format.physical.data(), format.physical.size()}), "MXCT: invalid physical format");
        require(!extra || (format.physical[Key + Codec] == Octets &&
                format.physical[Value + Codec] == Octets), "MXCT: unexpected codec extension");
        return format;
    }

    inline MDBX_db_flags_t physical_flags(const MapFormat& format) {
        require(valid({format.physical.data(), format.physical.size()}), "MXCT: unsupported descriptor");
        return format.physical[Flags] == IntegerFlags ? MDBX_INTEGERKEY : MDBX_DB_DEFAULTS;
    }

    inline void check_name(MDBX_env* env, const std::string& name) {
        const auto key_limit = mdbx_env_get_maxkeysize_ex(env, MDBX_DB_DEFAULTS);
        const auto value_limit = mdbx_env_get_maxvalsize_ex(env, MDBX_DB_DEFAULTS);
        require(!name.empty() && name.find('\0') == std::string::npos && !is_reserved_dbi_name(name) &&
                name.size() <= UINT32_MAX && key_limit > 0 && value_limit >= 24 &&
                name.size() <= static_cast<std::size_t>(key_limit) &&
                name.size() <= static_cast<std::size_t>(value_limit - 24),
                "MXCT: invalid application DBI name");
    }

    // No DBI is opened on lookup. The connection binds this handle once,
    // before publishing the environment, and revokes it on close.
    class Catalog {
    public:
        static bool present(MDBX_txn* txn) {
            return dbi_detail::catalog_contains(txn, "_mdbxc_formats");
        }

        static Catalog bind(MDBX_txn* txn, bool initialize) {
            require(present(txn) != initialize, "MXCT: catalog missing or already present");
            Catalog result;
            check_mdbx(mdbx_dbi_open(txn, catalog_name(), initialize ? MDBX_CREATE : MDBX_DB_DEFAULTS,
                                     &result.m_dbi), "Open MXCT catalog");
            unsigned flags = 0, state = 0;
            check_mdbx(mdbx_dbi_flags_ex(txn, result.m_dbi, &flags, &state), "Check MXCT order");
            require(!flags && (state & MDBX_DBI_FRESH), "MXCT: unverified catalog order");
            if (initialize) {
                HeaderRecord header;
                os_random_bytes(header.lineage.data(), header.lineage.size());
                result.put_header(txn, header, MDBX_NOOVERWRITE);
            }
            result.m_lineage = result.read_header(txn).lineage;
            return result;
        }

        bool active() const noexcept { return m_dbi != 0; }

        HeaderRecord read_header(MDBX_txn* txn) const {
            Byte key = 0;
            const auto header = decode_header(fetch(txn, &key, 1));
            require(m_lineage == Lineage{} || m_lineage == header.lineage, "MXCT: catalog lineage changed");
            return header;
        }

        Association lookup(MDBX_txn* txn, const std::string& name) const {
            check_name(mdbx_txn_env(txn), name);
            const HeaderRecord header = read_header(txn);
            const auto mapping = fetch(txn, name.data(), name.size());
            if (!mapping.data) return Association{};
            Association result;
            result.lineage = header.lineage;
            result.id = decode_mapping(mapping, header.last);
            const auto key = revision_key(result.id);
            result.format = decode_revision(fetch(txn, key.data(), key.size()), name);
            require(!retired(txn, result.id), "MXCT: retired incarnation");
            return result;
        }

        void verify(MDBX_txn* txn, const std::string& name, const Association& expected,
                    MDBX_dbi dbi) const {
            require(expected.id && lookup(txn, name) == expected, "MXCT: wrong format or incarnation");
            unsigned flags = 0;
            check_mdbx(mdbx_dbi_flags(txn, dbi, &flags), "Check MXCT user DBI");
            require(flags == static_cast<unsigned>(physical_flags(expected.format)),
                    "MXCT: incompatible user DBI flags");
        }

        // Must run in the same writer as creation/adoption. Caller makes
        // every failure abort-only, including a failed seed or readback.
        Association associate(MDBX_txn* txn, const std::string& name, const MapFormat& format) const {
            check_name(mdbx_txn_env(txn), name);
            physical_flags(format);
            auto header = read_header(txn);
            require(header.last != UINT64_MAX, "MXCT: incarnation counter exhausted");
            require(!fetch(txn, name.data(), name.size()).data, "MXCT: already registered");
            const auto id = ++header.last;
            require(!retired(txn, id), "MXCT: attempted reuse of retired ID");
            const auto key = revision_key(id);
            const auto extra = format.encoded() ? format.codec.size() : 0;
            require(name.size() + 24 + extra <= static_cast<std::size_t>(
                    mdbx_env_get_maxvalsize_ex(mdbx_txn_env(txn), MDBX_DB_DEFAULTS)),
                    "MXCT: record too large");
            std::vector<Byte> revision(24 + name.size() + extra);
            write_be(revision.data(), name.size(), 4);
            std::memcpy(revision.data() + 4, name.data(), name.size());
            // Prefix the descriptor: truncating an encoded record must
            // never turn it into a valid plain string/string revision.
            auto* payload = revision.data() + 4 + name.size();
            if (extra) std::memcpy(payload, format.codec.data(), extra);
            std::memcpy(payload + extra, format.physical.data(), format.physical.size());
            std::array<Byte, 12> mapping{};
            write_be(mapping.data(), id, 8);
            write_be(mapping.data() + 8, 1, 4);
            put(txn, key.data(), key.size(), revision.data(), revision.size(), MDBX_NOOVERWRITE);
            put(txn, name.data(), name.size(), mapping.data(), mapping.size(), MDBX_NOOVERWRITE);
            put_header(txn, header, MDBX_CURRENT);
            const auto result = lookup(txn, name);
            require(result.id == id && result.format == format, "MXCT: registration readback failed");
            return result;
        }

        // Never deduce a codec from flags or bytes. The external assertion
        // selects it; even one contradictory physical row vetoes the writer.
        void adopt(MDBX_txn* txn, const V101Inventory& inventory, bool first) const {
            require(!inventory.tables.empty() && inventory.abi == supported_abi() &&
                    inventory.abi != V101Inventory::Abi::Unknown && !inventory.evidence.empty() &&
                    inventory.evidence.size() <= 255 && inventory.evidence.find('\0') == std::string::npos,
                    "MXCT: unsupported ABI or missing operator evidence");
            const auto prior = read_header(txn);
            require(prior.last == (first ? 0 : inventory.tables.size()), "MXCT: conflicting inventory");
            std::vector<Byte> claim = {'M', 'X', 'A', 1, static_cast<Byte>(inventory.abi)};
            claim.insert(claim.end(), inventory.evidence.begin(), inventory.evidence.end());
            const Byte key[] = {0, 3};
            if (first) put(txn, key, sizeof(key), claim.data(), claim.size(), MDBX_NOOVERWRITE);
            const auto recorded = evidence(txn);
            require(recorded.size == claim.size() &&
                    std::memcmp(recorded.data, claim.data(), claim.size()) == 0,
                    "MXCT: conflicting provenance");
            std::uint64_t id = 0;
            for (const auto& map : inventory.tables) {
                check_name(mdbx_txn_env(txn), map.name);
                const auto format = verify_legacy_map(txn, map);
                const auto entry = first ? associate(txn, map.name, format) : lookup(txn, map.name);
                ++id;
                require(entry.id == id && entry.format == format, "MXCT: conflicting adoption");
            }
        }

        struct InventorySize {
            std::uint64_t entries;
            std::uint64_t internal;
        };

        // A cheap snapshot check after an exclusive audit. Managed registrations
        // preserve the v1 partition atomically; native alterations are unsupported.
        InventorySize inspect_size(MDBX_txn* txn) const {
            constexpr std::uint64_t internal = 1; // v1 binds exactly one private catalog
            const auto header = read_header(txn);
            const auto metadata = evidence(txn).data ? 2u : 1u;
            MDBX_stat stat;
            check_mdbx(mdbx_dbi_stat(txn, m_dbi, &stat, sizeof(stat)), "Inspect MXCT size");
            require(stat.ms_entries >= metadata && (stat.ms_entries - metadata) % 2 == 0 &&
                    (stat.ms_entries - metadata) / 2 == header.last &&
                    (metadata == 1 || header.last), "MXCT: inconsistent record count");
            MDBX_dbi main;
            check_mdbx(mdbx_dbi_open(txn, nullptr, MDBX_DB_DEFAULTS, &main), "Inspect inventory");
            check_mdbx(mdbx_dbi_stat(txn, main, &stat, sizeof(stat)), "Read inventory size");
            require(stat.ms_entries == header.last + internal && present(txn),
                    "MXCT: unidentified or missing table");
            return InventorySize{stat.ms_entries, internal};
        }

        // Exactly one mapping + revision per incarnation. Walk the MainDB
        // once at exclusive open, never at transaction admission or CRUD.
        void audit(MDBX_txn* txn) const {
            const auto size = inspect_size(txn);

            // Do not call MDBX recursively or propagate exceptions through C.
            struct Inventory {
                std::vector<std::pair<std::string, MDBX_db_flags_t>> names;
                std::exception_ptr failure;
            } inventory;
            const auto inspect = [](void* context, const MDBX_txn*, const MDBX_val* name,
                                    MDBX_db_flags_t flags, const MDBX_stat*, MDBX_dbi) noexcept -> int {
                auto& out = *static_cast<Inventory*>(context);
                try {
                    require(name && name->iov_base && name->iov_len, "MXCT: invalid DBI name");
                    out.names.emplace_back(std::string(static_cast<const char*>(name->iov_base),
                                                       name->iov_len), flags);
                    return MDBX_SUCCESS;
                } catch (...) {
                    out.failure = std::current_exception();
                    return MDBX_RESULT_TRUE;
                }
            };
            const int rc = mdbx_enumerate_tables(txn, inspect, &inventory);
            if (inventory.failure) std::rethrow_exception(inventory.failure);
            check_mdbx(rc, "Enumerate MXCT inventory");
            require(inventory.names.size() == size.entries, "MXCT: MainDB data not supported");
            for (const auto& table : inventory.names) {
                if (table.first == catalog_name()) continue;
                // Revision embeds the exact name, so two names cannot claim
                // the same ID. The count proves there are no unused IDs.
                const auto entry = lookup(txn, table.first);
                require(entry.id && table.second == physical_flags(entry.format),
                        "MXCT: missing table or mismatched flags");
            }
        }

    private:
        static V101Inventory::Abi supported_abi() noexcept {
            using Abi = V101Inventory::Abi;
            if (CHAR_BIT != 8 || sizeof(void*) != 8 || sizeof(int) != 4 ||
                (sizeof(long) != 4 && sizeof(long) != 8)) return Abi::Unknown;
            if (host_order() == Little) return sizeof(long) == 8 ? Abi::LittleLP64 : Abi::LittleLLP64;
            if (host_order() == Big) return sizeof(long) == 8 ? Abi::BigLP64 : Abi::BigLLP64;
            return Abi::Unknown;
        }

        MappedBytes evidence(MDBX_txn* txn) const {
            const Byte key[] = {0, 3};
            const auto v = fetch(txn, key, sizeof(key));
            require(!v.data || (v.size >= 6 && v.size <= 260 && std::memcmp(v.data, "MXA\1", 4) == 0 &&
                    v.data[4] >= 1 && v.data[4] <= 4 && !std::memchr(v.data + 5, 0, v.size - 5)),
                    "MXCT: invalid adoption record");
            return v;
        }

        static MapFormat verify_legacy_map(MDBX_txn* txn, const V101Inventory::Map& map) {
            MapFormat format;
            const bool narrow = map.keys == V101Inventory::Keys::U32;
            require(narrow ? make<std::uint32_t, std::uint32_t>(format.physical)
                           : map.keys == V101Inventory::Keys::U64 && make<std::uint64_t, std::uint32_t>(format.physical),
                    "MXCT: unsupported v1.0.1 profile");
            const auto width = narrow ? 4u : 8u;
            require(format.physical[Key + Width] == width, "MXCT: incompatible native key width");
            MDBX_dbi dbi;
            check_mdbx(mdbx_dbi_open(txn, map.name.c_str(), MDBX_INTEGERKEY, &dbi), "Open v1.0.1 table");
            unsigned flags = 0, state = 0;
            check_mdbx(mdbx_dbi_flags_ex(txn, dbi, &flags, &state), "Inspect v1.0.1 table");
            require(flags == MDBX_INTEGERKEY && (state & MDBX_DBI_FRESH), "MXCT: unverified v1.0.1 order");
            MdbxCursorGuard cursor;
            check_mdbx(mdbx_cursor_open(txn, dbi, cursor.out()), "Audit v1.0.1 rows");
            MDBX_val key, value;
            int rc = mdbx_cursor_get(cursor.get(), &key, &value, MDBX_FIRST);
            std::uint64_t previous = 0;
            for (const auto& row : map.rows) {
                require(rc != MDBX_NOTFOUND, "MXCT: missing row");
                check_mdbx(rc, "Read v1.0.1 row");
                const auto small = static_cast<std::uint32_t>(row.first);
                require((&row == &map.rows.front() || row.first > previous) &&
                        (!narrow || small == row.first) &&
                        key.iov_len == width && value.iov_len == sizeof(row.second) &&
                        std::memcmp(key.iov_base, narrow ? static_cast<const void*>(&small) : &row.first, width) == 0 &&
                        std::memcmp(value.iov_base, &row.second, sizeof(row.second)) == 0,
                        "MXCT: v1.0.1 row mismatch");
                previous = row.first;
                rc = mdbx_cursor_get(cursor.get(), &key, &value, MDBX_NEXT);
            }
            if (rc != MDBX_NOTFOUND) {
                check_mdbx(rc, "Finish v1.0.1 row verification");
                require(false, "MXCT: unexpected v1.0.1 row");
            }
            return format;
        }

        MDBX_dbi m_dbi = 0;
        Lineage m_lineage{};

        static std::array<Byte, 14> revision_key(std::uint64_t id) {
            std::array<Byte, 14> key = {{0, 1}};
            write_be(key.data() + 2, id, 8);
            write_be(key.data() + 10, 1, 4);
            return key;
        }

        bool retired(MDBX_txn* txn, std::uint64_t id) const {
            std::array<Byte, 10> key = {{0, 2}};
            write_be(key.data() + 2, id, 8);
            return fetch(txn, key.data(), key.size()).data != nullptr;
        }

        MappedBytes fetch(MDBX_txn* txn, const void* key, std::size_t length) const {
            require(active(), "MXCT: no bound catalog");
            const auto k = SerializeScratch::view(key, length);
            MDBX_val v;
            const int rc = mdbx_get(txn, m_dbi, &k, &v);
            if (rc == MDBX_NOTFOUND) return {nullptr, 0};
            check_mdbx(rc, "Read MXCT record");
            require(v.iov_base && v.iov_len, "MXCT: empty record");
            return {static_cast<const Byte*>(v.iov_base), v.iov_len};
        }

        void put(MDBX_txn* txn, const void* key, std::size_t length, const void* data,
                 std::size_t size, MDBX_put_flags_t flags) const {
            auto k = SerializeScratch::view(key, length), v = SerializeScratch::view(data, size);
            check_mdbx(mdbx_put(txn, m_dbi, &k, &v, flags), "Write MXCT record");
#           if defined(MDBXC_TEST_INJECT_CATALOG_FAILURE)
            auto& fail = fail_after_catalog_write();
            if (fail && !--fail) throw MdbxException("Injected catalog error", MDBX_EIO);
#           endif
        }

        void put_header(MDBX_txn* txn, const HeaderRecord& header, MDBX_put_flags_t flags) const {
            const Byte key = 0;
            const auto bytes = encode_header(header);
            put(txn, &key, 1, bytes.data(), bytes.size(), flags);
        }
    };

} // namespace storage_v1
} // namespace detail
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_STORAGE_CATALOG_HPP_INCLUDED
