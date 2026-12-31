#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_LOGICAL_ILOGICAL_RECOVERY_PEER_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_LOGICAL_ILOGICAL_RECOVERY_PEER_HPP_INCLUDED

/// \file logical/ILogicalRecoveryPeer.hpp
/// \brief Optional peer contract for logical-aware fresh-replica recovery.

#include <stdexcept>

#include "logical_recovery.hpp"

namespace mdbxc {
namespace sync {

    class CancellationToken;

    /// \brief Capability-gated peer for the separate logical recovery route.
    class ILogicalRecoveryPeer {
    public:
        /// \brief Keep the peer alive until every recovery attempt returns.
        /// \thread_safety Not thread-safe.
        virtual ~ILogicalRecoveryPeer() {}

        /// \brief Advertise an optional recovery path without opening a session.
        /// \return False unless explicitly supported by the implementation.
        /// \thread_safety Conditionally thread-safe: follow the concrete peer contract.
        virtual bool supports_logical_recovery() const { return false; }

        /// \brief Reject a page request when the peer has no logical recovery support.
        /// \return No response from this default implementation.
        /// \throws std::logic_error Unless overridden.
        /// \thread_safety Conditionally thread-safe: follow the concrete peer contract.
        /// \note No raw fallback is implied.
        virtual LogicalRecoveryResponse logical_recovery(
                const LogicalRecoveryRequest&) {
            throw std::logic_error(
                "Sync peer does not support logical recovery");
        }

        /// \brief Performs logical recovery with optional cancellation.
        /// \details The default preserves existing peers that do not own an
        /// interruptible recovery transport operation.
        virtual LogicalRecoveryResponse logical_recovery_with_cancel(
                const LogicalRecoveryRequest& request,
                const CancellationToken* cancel_token = nullptr) {
            (void)cancel_token;
            return logical_recovery(request);
        }
    };

} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_LOGICAL_ILOGICAL_RECOVERY_PEER_HPP_INCLUDED
