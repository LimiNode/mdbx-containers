#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_NAMED_DBI_LOOKUP_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_NAMED_DBI_LOOKUP_HPP_INCLUDED

/// \file NamedDbiLookup.hpp
/// \brief Snapshot-local catalog probes without binding or closing named handles.

namespace mdbxc {
namespace dbi_detail {

    // A MainDB miss proves absence. A hit can also be an application row:
    // callers must either bind the required registry (and fail on collision)
    // or confirm its kind via lookup_named_dbi. Do not enumerate on each write.
    inline bool catalog_contains(MDBX_txn* txn, const char* data, std::size_t length) {
        MDBX_dbi catalog;
        check_mdbx(mdbx_dbi_open(txn, nullptr, MDBX_DB_DEFAULTS, &catalog), "Open MDBX catalog");
        MDBX_val key{const_cast<char*>(data), length}, value;
        const int rc = mdbx_get(txn, catalog, &key, &value);
        if (rc == MDBX_NOTFOUND) return false;
        check_mdbx(rc, "Read MDBX catalog");
        return true;
    }

    template<std::size_t N>
    inline bool catalog_contains(MDBX_txn* txn, const char (&name)[N]) {
        return catalog_contains(txn, name, N - 1);
    }

    struct NamedDbiInfo {
        MDBX_db_flags_t flags = MDBX_DB_DEFAULTS;
        MDBX_stat stat{};
        MDBX_dbi handle = 0;
        bool found = false;
    };

    // Validate before a store retains a name for zero-terminated native calls.
    inline const std::string& checked_name(const std::string& name) {
        if (!detail::valid_native_name(name)) {
            throw std::invalid_argument("Invalid named DBI");
        }
        return name;
    }

    inline NamedDbiInfo lookup_named_dbi(MDBX_txn* txn, const std::string& name) {
        checked_name(name);
        NamedDbiInfo info;
        if (!catalog_contains(txn, name.data(), name.size())) return info;
        struct Match {
            const std::string& name;
            NamedDbiInfo& info;
        } match{name, info};
        const auto inspect = [](void* ctx, const MDBX_txn*, const MDBX_val* entry, MDBX_db_flags_t flags,
                                const MDBX_stat* stat, MDBX_dbi handle) noexcept -> int {
            auto& target = *static_cast<Match*>(ctx);
            if (entry->iov_len != target.name.size() ||
                std::memcmp(entry->iov_base, target.name.data(), entry->iov_len) != 0) {
                return MDBX_SUCCESS;
            }
            target.info.flags = flags;
            target.info.stat = *stat;
            target.info.handle = handle;
            target.info.found = true;
            return MDBX_RESULT_TRUE;
        };
        const int rc = mdbx_enumerate_tables(txn, inspect, &match);
        if (rc != MDBX_RESULT_TRUE) check_mdbx(rc, "Inspect named DBI");
        return info;
    }

    inline bool named_dbi_exists(MDBX_txn* txn, const std::string& name) {
        return lookup_named_dbi(txn, name).found;
    }

} // namespace dbi_detail
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_NAMED_DBI_LOOKUP_HPP_INCLUDED
