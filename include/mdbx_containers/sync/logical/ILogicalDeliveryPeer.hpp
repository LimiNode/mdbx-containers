#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_LOGICAL_I_LOGICAL_DELIVERY_PEER_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_LOGICAL_I_LOGICAL_DELIVERY_PEER_HPP_INCLUDED

/// \file logical/ILogicalDeliveryPeer.hpp
/// \brief Capability-gated peer interface for ordered logical delivery.

#include <cstddef>
#include <string>

#include "LogicalDeliveryProtocol.hpp"

namespace mdbxc {
namespace sync {

    class CancellationToken;

    /// \brief Optional transport boundary for ordered logical delivery.
    class ILogicalDeliveryPeer {
    public:
        /// \brief Destroy the peer only after dispatch and cancellation callbacks finish.
        /// \thread_safety Not thread-safe.
        virtual ~ILogicalDeliveryPeer() {}

        /// \brief Discover peer identity before selecting delivery semantics.
        /// \return Capabilities and identity; no sequence is acknowledged by this exchange.
        /// \thread_safety Conditionally thread-safe: follow the concrete peer contract.
        virtual LogicalDeliveryHello logical_delivery_hello() = 0;

        /// \brief Deliver without a receiver-bound request.
        /// \param envelope Borrowed immutable delivery with original identity.
        /// \param bounds Optional codec limits, valid only during this call.
        /// \return Peer reply. Validate the ACK before advancing or pruning the outbox.
        /// \thread_safety Conditionally thread-safe: follow the concrete peer contract.
        /// \note After an ambiguous failure retry the exact pending envelope; do not generate a new
        ///      identity.
        virtual LogicalDeliveryAcknowledgement deliver_ordered_logical_delivery(
                const LogicalDeliveryEnvelope& envelope,
                const CodecBounds* bounds = nullptr) = 0;

        /// \brief Retrieves peer capabilities with optional cancellation.
        /// \details The default preserves existing logical peers that do not
        /// own an interruptible transport call.
        virtual LogicalDeliveryHello logical_delivery_hello_with_cancel(
                const CancellationToken* cancel_token = nullptr) {
            (void)cancel_token;
            return logical_delivery_hello();
        }

        /// \brief Delivers an envelope with optional cancellation.
        /// \details The default preserves the original envelope-only peer
        /// contract for existing source implementations.
        virtual LogicalDeliveryAcknowledgement
        deliver_ordered_logical_delivery_with_cancel(
                const LogicalDeliveryEnvelope& envelope,
                const CodecBounds* bounds = nullptr,
                const CancellationToken* cancel_token = nullptr) {
            (void)cancel_token;
            return deliver_ordered_logical_delivery(envelope, bounds);
        }

        /// \brief Delivers one receiver-bound request with sender context.
        /// \details An envelope-only peer cannot prove that it received the
        /// selected receiver route, so it must not be used for ordered delivery.
        virtual LogicalDeliveryAcknowledgement deliver_ordered_logical_request(
                const LogicalDeliveryRequest& request,
                const CodecBounds* bounds = nullptr) {
            (void)bounds;
            LogicalDeliveryAcknowledgement acknowledgement;
            acknowledgement.destination_db_uuid =
                request.envelope.destination_db_uuid;
            acknowledgement.receiver_node_id = request.receiver_node_id;
            acknowledgement.origin_node_id = request.envelope.origin_node_id;
            acknowledgement.ok = false;
            acknowledgement.error =
                "Logical delivery peer does not implement receiver-bound requests";
            return acknowledgement;
        }

        /// \brief Delivers a request with optional cancellation.
        virtual LogicalDeliveryAcknowledgement
        deliver_ordered_logical_request_with_cancel(
                const LogicalDeliveryRequest& request,
                const CodecBounds* bounds = nullptr,
                const CancellationToken* cancel_token = nullptr) {
            (void)cancel_token;
            return deliver_ordered_logical_request(request, bounds);
        }
    };

    /// \brief Outcome of sending pending deliveries to one peer.
    struct LogicalDeliveryDispatchResult {
        /// \brief Overall dispatch status, not proof that no writes occurred on failure.
        bool ok = true;
        /// \brief Advisory classification; resolve identity conflicts before retry.
        bool retryable = false;
        /// \brief Successful sends counted in this result, not a durable cursor.
        std::size_t delivered = 0u;
        /// \brief Reported prefix; reconcile with the persisted sender position after errors.
        std::uint64_t acknowledged_through = 0u;
        /// \brief Diagnostic text, not a recovery token.
        std::string error;

        /// \brief Report a dispatch failure without changing the outbox.
        /// \param message Diagnostic copied to the result.
        /// \param is_retryable Whether another attempt might succeed; no retry is scheduled.
        /// \return Failed result with no progress recorded in this value. Query durable progress
        ///      separately.
        /// \thread_safety Thread-safe.
        static LogicalDeliveryDispatchResult failure(
                const std::string& message,
                bool is_retryable = false) {
            LogicalDeliveryDispatchResult out;
            out.ok = false;
            out.retryable = is_retryable;
            out.error = message;
            return out;
        }
    };

} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_LOGICAL_I_LOGICAL_DELIVERY_PEER_HPP_INCLUDED
