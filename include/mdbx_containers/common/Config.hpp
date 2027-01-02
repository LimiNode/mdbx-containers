#pragma once
#ifndef MDBX_CONTAINERS_HEADER_COMMON_CONFIG_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_COMMON_CONFIG_HPP_INCLUDED

/// \file Config.hpp
/// \brief Configuration options used when opening an MDBX environment.

#include <limits>

namespace mdbxc {

    namespace detail {
        // Paths and named DBIs cross a zero-terminated native boundary.
        // Keys and values use explicit lengths and are deliberately not checked here.
        inline bool valid_native_name(const std::string& name) noexcept {
            return !name.empty() && name.find('\0') == std::string::npos;
        }
    }

    /// Experimental MXCT v1 admission. Initialization is explicit and
    /// consumes one named DBI. Checked access currently requires exclusive
    /// ownership, supported maps or singletons and no sync engine.
    enum class StorageMode { Unchecked, Checked, InitializeEmpty };

    /// Explicit operator attestation for a private, backed-up v1.0.1 copy.
    /// Only same-ABI native uint32/64 -> uint32 maps, built-in comparator,
    /// no other writers or DBIs. Supply the entire independently known
    /// inventory, not guesses derived from the file being admitted.
    struct V101Inventory {
        enum class Abi { Unknown, LittleLP64, LittleLLP64, BigLP64, BigLLP64 };
        enum class Keys { U32, U64 };
        struct Map {
            std::string name;
            Keys keys;
            // Strictly increasing native unsigned keys and exact values.
            std::vector<std::pair<std::uint64_t, std::uint32_t>> rows;
        };
        Abi abi = Abi::Unknown;
        std::string evidence; ///< Unique external audit reference (not a secret).
        std::vector<Map> tables;
    };

    /// \class Config
    /// \ingroup mdbxc_core
    /// \brief Parameters used by \ref Connection to create the MDBX environment.
    ///
    /// Each option corresponds to an MDBX flag or setting. See
    /// \ref config_page for a detailed description of how these values
    /// influence the database. Geometry applies to creation and ordinary
    /// unchecked writable opens. Checked profiles inherit the geometry of
    /// existing environments, including during initialization or adoption.
    /// Keep the path and storage format stable for the entire connect call.
    class Config {
    public:
        /// \brief Use defaults, then assign options by name.
        /// \details A user-provided constructor prevents positional settings
        /// from silently changing meaning when a field is added (C++17).
        /// Only pathname can throw during initialization; revisit noexcept
        /// if another potentially throwing initializer is introduced.
        Config() noexcept(noexcept(std::string())) {}

        std::string pathname;                   ///< Path to the database file or directory containing the database.
        int64_t size_lower  = -1;               ///< Lower bound for database size.
        int64_t size_now    = -1;               ///< Current size of the database.
        int64_t size_upper  = -1;               ///< Upper bound for database size.
        int64_t growth_step = 16 * 1024 * 1024; ///< Step size for database growth.
        int64_t shrink_threshold = 16 * 1024 * 1024; ///< Threshold for database shrinking.

        /// \brief Page size for a new database: 0 requests the MDBX minimum, not its
        /// automatic default. Explicit sizes are powers of two from 256 to 65536.
        /// An existing database retains its page size.
        int64_t page_size   = 0;
        int64_t max_readers = 0;                ///< Maximum reader slots; use 0 for the default (twice the CPU count).
        int64_t max_dbs = 10;                   ///< Maximum number of named databases (DBI) in the environment.
        int64_t max_dupsort_value_size = -1;        ///< Proactive MDBX_DUPSORT duplicate value size limit; <= 0 disables it.

        /// \brief Open the environment with MDBX_RDONLY.
        /// Table wrappers open existing DBIs only in this mode, and missing
        /// directories are not created.
        bool read_only = false;
        bool readahead = true;                  ///< Whether to enable OS readahead for sequential access.
        bool no_subdir = true;                  ///< Whether to store the database in a single file instead of a directory.

        /// \brief Require a non-relaxed native mode when opening for writes. False
        /// allows joining a relaxed writer; it does not request weaker writes.
        bool sync_durable = true;
        bool writemap_mode = false;             ///< Whether to map the database with MDBX_WRITEMAP for direct modification.
        bool relative_to_exe = false;           ///< Whether to resolve a relative path relative to the executable directory.

        /// \brief Record built-in comparator provenance when ordinary wrappers or managed
        /// sync first bind tables. Strict typed initialization records its own proof.
        /// This is not a DBI lifetime policy. Enable before ordinary first-open
        /// if the DBI will later need a strict typed wrapper. Native binding
        /// changes are not supported while sharing this Connection.
        bool track_table_bindings = false;

        /// \brief Storage admission policy. Unchecked cannot establish legacy compatibility.
        StorageMode storage_mode = StorageMode::Unchecked;
        
        /// \brief Check the same static preconditions used before a native open.
        /// \return True for a valid request, not a guarantee of available files,
        /// geometry, reader slots, named handles, format or effective flags.
        /// \thread_safety Conditionally thread-safe: do not modify this object concurrently.
        bool validate() const noexcept {
            return validation_result() == MDBX_SUCCESS;
        }

    private:
        friend class Connection;

        // Both supported providers cap reader slots at 32767 (internal MDBX_READERS_LIMIT).
        static unsigned reader_limit() noexcept {
            return (std::numeric_limits<std::int16_t>::max)();
        }

        int validation_result() const noexcept {
            if (storage_mode != StorageMode::Unchecked && storage_mode != StorageMode::Checked &&
                (storage_mode != StorageMode::InitializeEmpty || read_only))
                return MDBX_INCOMPATIBLE;
            if (!detail::valid_native_name(pathname) || max_dbs < 1 || max_dbs > MDBX_MAX_DBI ||
                max_readers < 0 || max_readers > reader_limit())
                return MDBX_EINVAL;
            if (page_size != 0 && (page_size < MDBX_MIN_PAGESIZE || page_size > MDBX_MAX_PAGESIZE ||
                                   (page_size & (page_size - 1)) != 0))
                return MDBX_EINVAL;
            for (auto size : {size_lower, size_now, size_upper, growth_step, shrink_threshold}) {
                if (size < -1 || size > (std::numeric_limits<std::intptr_t>::max)())
                    return MDBX_EINVAL;
            }
            // -1 means keep/default independently for each component.
            if ((size_now != -1 && size_lower > size_now) ||
                (size_upper != -1 && (size_lower > size_upper || size_now > size_upper)))
                return MDBX_EINVAL;
            return MDBX_SUCCESS;
        }
    };

}; // mdbxc

#endif // MDBX_CONTAINERS_HEADER_COMMON_CONFIG_HPP_INCLUDED
