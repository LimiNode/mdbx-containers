#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_CORE_CONFLICTPOLICY_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_CORE_CONFLICTPOLICY_HPP_INCLUDED

/// \file core/ConflictPolicy.hpp
/// \brief Raw apply policies for ordinary and explicitly versioned tables.

namespace mdbxc {
namespace sync {

    /// \brief Selects whether raw apply can resolve explicitly versioned writes.
    enum class ConflictPolicy {
        /// \brief Refuses detected conflicts rather than resolving them.
        /// \details Ordinary unversioned puts still replace values in apply
        /// order. This does not detect competing live writes to the same key
        /// or prove that two nodes share the same history.
        Reject,
        /// \brief Applies the greatest application-provided source version.
        /// \details Narrow v1 support applies to DBIs registered by
        /// \c VersionedKeyValueTable. Those DBIs accept only revisioned raw
        /// \c Put and \c Delete operations. Ordinary DBIs keep raw sync on
        /// the same engine. Source version bytes are compared lexicographically,
        /// then \c NodeId breaks an equal-version tie deterministically.
        /// It is not wall-clock LWW.
        LastWriterWins,
    };

} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_CORE_CONFLICTPOLICY_HPP_INCLUDED
