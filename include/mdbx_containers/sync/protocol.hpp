#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_PROTOCOL_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_PROTOCOL_HPP_INCLUDED

/// \file protocol.hpp
/// \brief Transport-level request and response structures for sync.

#include "config.hpp"

#if MDBXC_SYNC_ENABLED
#include "core.hpp"
#include "protocol/codec_flags.hpp"
#include "protocol/CodecBounds.hpp"
#include "protocol/ChangeOp.hpp"
#include "protocol/ChangeBatch.hpp"
#include "protocol/ChangeBatchCodec.hpp"
#include "protocol/IdentityProvider.hpp"
#include "protocol/SyncCursor.hpp"
#include "protocol/FullSnapshotProtocol.hpp"
#include "protocol/SelectiveReplicationProtocol.hpp"
#endif

#if MDBXC_SYNC_ENABLED

namespace mdbxc {
namespace sync {

    /// \brief Machine-readable classification for sync-level response errors.
    /// \details This classifies errors produced by the sync protocol or
    /// engine itself. Transport-local failures such as HTTP status codes,
    /// WebSocket close codes, authentication rejection, and rate limits remain
    /// represented by transport retry hints and adapter metadata.
    enum class SyncResponseErrorCode : std::uint16_t {
        None                    = 0, ///< No structured sync error.
        DbIdMismatch            = 1, ///< Request targeted a different db_id.
        UnsupportedFullSnapshot = 2, ///< Peer does not provide full snapshots.
        ApplyConflict           = 3, ///< Push apply failed on a sync conflict.
        SnapshotRequired        = 4, ///< Requested changelog history was pruned.
        BatchTooLarge           = 5, ///< A batch, page or snapshot exceeds a size or codec bound.
        SnapshotNotConfigured   = 6, ///< Responder has no enabled snapshot export.
        SnapshotSessionInvalid  = 7, ///< Snapshot session is unknown, expired, or mismatched.
        SnapshotSessionBusy     = 8, ///< Responder reached its bounded snapshot-session capacity.
        SnapshotLogicalStateUnsupported = 9, ///< Snapshot cannot transfer persisted logical state.
    };

    /// \brief Returns a stable diagnostic name for a sync response error code.
    inline const char* sync_response_error_code_name(
            SyncResponseErrorCode code) {
        switch (code) {
            case SyncResponseErrorCode::None:
                return "none";
            case SyncResponseErrorCode::DbIdMismatch:
                return "db_id_mismatch";
            case SyncResponseErrorCode::UnsupportedFullSnapshot:
                return "unsupported_full_snapshot";
            case SyncResponseErrorCode::ApplyConflict:
                return "apply_conflict";
            case SyncResponseErrorCode::SnapshotRequired:
                return "snapshot_required";
            case SyncResponseErrorCode::BatchTooLarge:
                return "batch_too_large";
            case SyncResponseErrorCode::SnapshotNotConfigured:
                return "snapshot_not_configured";
            case SyncResponseErrorCode::SnapshotSessionInvalid:
                return "snapshot_session_invalid";
            case SyncResponseErrorCode::SnapshotSessionBusy:
                return "snapshot_session_busy";
            case SyncResponseErrorCode::SnapshotLogicalStateUnsupported:
                return "snapshot_logical_state_unsupported";
        }
        return "unknown";
    }

    /// \brief Request from a replica to a primary node for new change batches.
    struct PullRequest {
        NodeId       requester{};
        DbId         db_id{};
        SyncCursor   have;
        std::uint64_t max_batches = 1000;
        /// \brief Soft target for the total encoded batch bytes in one page.
        /// \details A single retained batch may exceed this value and still be
        /// returned alone when it does not exceed \c max_single_batch_bytes.
        std::uint64_t max_bytes   = 4ULL * 1024ULL * 1024ULL;
        /// \brief Requests a full snapshot instead of an incremental delta.
        /// \details The first snapshot request has both session fields empty.
        /// Later pages repeat the server-issued id and continuation unchanged.
        /// Responders without an enabled export reject this mode explicitly
        /// rather than treating it as changelog replay.
        bool         request_full_snapshot = false;
        /// \brief Opaque id of an already-open full snapshot session.
        std::string  full_snapshot_id;
        /// \brief Opaque token for the immediate next snapshot chunk.
        std::string  full_snapshot_continuation;
        /// \brief Cooperative cancellation token for this transport call.
        /// \details Optional; default-constructed tokens never cancel.
        /// Transports may poll it while waiting on interruptible operations.
        CancellationToken cancel_token;
        /// \brief Hard limit for one encoded retained batch or full snapshot chunk.
        /// \details Responders reject a pull with \c BatchTooLarge when the
        /// next required retained batch or indivisible snapshot operation with
        /// metadata exceeds this value. This differs from \c max_bytes, a soft
        /// target. Structural and transport bounds apply independently.
        std::uint64_t max_single_batch_bytes = 4ULL * 1024ULL * 1024ULL;
    };

    /// \brief Response to a \c PullRequest.
    struct PullResponse {
        SyncCursor               remote_have;
        /// \brief Latest known changelog tail on the responder.
        /// \details Used for best-effort progress estimates. When
        /// \c remote_tail_known is false, the responder could not provide a
        /// reliable tail cursor for this page.
        SyncCursor               remote_tail;
        bool                     remote_tail_known = false;
        std::vector<ChangeBatch> batches;
        bool                     has_more = false;
        /// \brief True only when this response carries one full snapshot chunk.
        /// \details Snapshot pages never also carry incremental batches. When
        /// set, \c has_more must equal \c snapshot_chunk.has_more.
        bool                     is_full_snapshot = false;
        FullSnapshotChunk        snapshot_chunk;
        bool                     ok       = true;
        std::string              error;
        /// \brief Optional machine-readable sync-level error code.
        /// \details \c None means there is no structured sync classification;
        /// callers may still inspect \c ok and \c error. When set on
        /// \c ok=false responses, \c error_retryable describes whether the
        /// failure can be recovered by protocol progress such as re-pulling
        /// missing batches or resending after a fresher cursor. It does not
        /// mean blindly replaying the identical request is always useful.
        SyncResponseErrorCode    error_code = SyncResponseErrorCode::None;
        bool                     error_retryable = false;
    };

    /// \brief Request carrying changes that the sender wants the receiver to
    /// apply.
    struct PushRequest {
        NodeId                   sender{};
        DbId                     db_id{};
        std::vector<ChangeBatch> batches;
        /// \brief Cooperative cancellation token for this transport call.
        /// \details Optional; default-constructed tokens never cancel.
        CancellationToken        cancel_token;
    };

    /// \brief Response to a \c PushRequest.
    struct PushResponse {
        SyncCursor               receiver_have;
        bool                     ok = true;
        std::string              error;
        /// \brief Optional machine-readable sync-level error code.
        /// \details \c None means there is no structured sync classification;
        /// callers may still inspect \c ok and \c error. When set on
        /// \c ok=false responses, \c error_retryable describes whether the
        /// failure can be recovered by protocol progress such as re-pulling
        /// missing batches or resending after a fresher cursor. It does not
        /// mean blindly replaying the identical request is always useful.
        SyncResponseErrorCode    error_code = SyncResponseErrorCode::None;
        bool                     error_retryable = false;
    };

} // namespace sync
} // namespace mdbxc

#endif

#endif // MDBX_CONTAINERS_HEADER_SYNC_PROTOCOL_HPP_INCLUDED
