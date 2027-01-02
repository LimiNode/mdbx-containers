#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_TRANSPORT_WEBSOCKETTRANSPORT_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_TRANSPORT_WEBSOCKETTRANSPORT_HPP_INCLUDED

/// \file transport/WebSocketTransport.hpp
/// \brief Framework-neutral WebSocket-shaped adapter for sync transport DTOs.
/// \details
/// This header does not open sockets and does not depend on any WebSocket
/// library. It defines a synchronous request/response message seam over
/// complete binary WebSocket messages encoded by a sync wire codec.
/// Concrete bindings own connection setup, authentication headers, ping/pong,
/// fragmentation/reassembly, backpressure, retries, and socket cancellation.

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "TransportMessageCodec.hpp"

namespace mdbxc {
namespace sync {

    /// \brief Retry classification for adapter-level WebSocket close codes.
    enum class WebSocketSyncCloseRetryClass : std::uint8_t {
        Success,
        Retryable,
        Permanent
    };

    /// \brief Classifies WebSocket close codes for sync retry policy.
    /// \details Codes 1005 and 1006 are local observations rather than close
    /// frame status values, but adapters commonly surface them to callers.
    inline WebSocketSyncCloseRetryClass
    classify_websocket_sync_close_code(unsigned close_code) {
        switch (close_code) {
            case 1000:
                return WebSocketSyncCloseRetryClass::Success;
            case 1001:
            case 1005:
            case 1006:
            case 1011:
            case 1012:
            case 1013:
            case 1014:
                return WebSocketSyncCloseRetryClass::Retryable;
            default:
                return WebSocketSyncCloseRetryClass::Permanent;
        }
    }

    /// \brief Returns true when a WebSocket close code is retryable.
    inline bool websocket_sync_close_code_is_retryable(
            unsigned close_code) {
        return classify_websocket_sync_close_code(close_code) ==
               WebSocketSyncCloseRetryClass::Retryable;
    }

    /// \brief Builds retry advice from a WebSocket close code.
    inline SyncTransportRetryHint websocket_sync_retry_hint(
            unsigned close_code) {
        SyncTransportRetryHint hint;
        const WebSocketSyncCloseRetryClass classification =
            classify_websocket_sync_close_code(close_code);
        if (classification == WebSocketSyncCloseRetryClass::Success) {
            return hint;
        }
        hint.available = true;
        hint.retryable =
            classification == WebSocketSyncCloseRetryClass::Retryable;
        return hint;
    }

    /// \brief Client-side bridge implemented by a concrete WebSocket library.
    /// \details \p binary_message must contain exactly one raw, logical
    /// delivery, or logical recovery request. Implementations return exactly
    /// one encoded response message or throw on transport failure.
    class IWebSocketSyncChannel {
    public:
        virtual ~IWebSocketSyncChannel() {}

        /// \brief Sends one binary sync message and waits for its response.
        /// \param binary_message Encoded sync request.
        /// \param cancel_token Local call-control token; it is not serialized.
        /// \return Encoded sync response.
        /// \note The v0.1 wire DTOs have no request id. Implementations must
        /// serialize concurrent exchanges on one connection unless the
        /// concrete WebSocket binding adds its own correlation layer.
        virtual std::vector<std::uint8_t> exchange_binary(
                const std::vector<std::uint8_t>& binary_message,
                const CancellationToken& cancel_token) = 0;

        /// \brief Best-effort cancellation hook for an in-flight exchange.
        virtual void request_cancel() {}

        /// \brief Returns retry advice for the most recent exchange failure.
        /// \details Channels that surface WebSocket close codes or
        /// framework-specific retry metadata may override this method. The
        /// default returns an unavailable hint.
        /// \return Retry hint for the last observed exchange failure.
        virtual SyncTransportRetryHint last_retry_hint() const {
            return SyncTransportRetryHint();
        }
    };

    /// \brief Server-side dispatcher from binary WebSocket messages to
    /// \c SyncEngine.
    class WebSocketSyncServer {
    public:
        /// \brief Bind a dispatcher without opening a socket.
        /// \param engine Borrowed engine; quiesce requests before destroying either object.
        /// \param bounds Copied request and response codec limits.
        explicit WebSocketSyncServer(SyncEngine& engine,
                                     const CodecBounds& bounds = CodecBounds())
            : m_engine(engine), m_bounds(bounds) {}

        /// \brief Handles one complete binary WebSocket message.
        /// \details Request messages produce response messages. Response
        /// messages are rejected because this server is not a forwarding relay.
        /// Malformed messages throw; concrete WebSocket bindings should map
        /// those failures to their close/error policy.
        /// \param binary_message One complete request, reassembled by the binding.
        /// \return Encoded reply; returning here does not confirm delivery to the client.
        std::vector<std::uint8_t> handle_binary_message(
                const std::vector<std::uint8_t>& binary_message) const {
            if (is_logical_delivery_message(binary_message)) {
                return handle_logical_delivery(binary_message);
            }
            if (is_logical_recovery_message(binary_message)) {
                return handle_logical_recovery(binary_message);
            }
            const TransportMessageType type =
                TransportMessageCodec::peek_message_type(
                    binary_message, &m_bounds);
            switch (type) {
                case TransportMessageType::PullRequest:
                    return handle_pull(binary_message);
                case TransportMessageType::PushRequest:
                    return handle_push(binary_message);
                case TransportMessageType::PullResponse:
                case TransportMessageType::PushResponse:
                    throw std::runtime_error(
                        "WebSocket sync server received response message");
            }
            throw std::runtime_error("Unexpected WebSocket sync message type");
        }

    private:
        static bool is_logical_delivery_message(
                const std::vector<std::uint8_t>& binary_message) {
            return binary_message.size() >=
                       LogicalDeliveryProtocolCodec::magic_size() &&
                   std::memcmp(&binary_message[0],
                               LogicalDeliveryProtocolCodec::magic(),
                               LogicalDeliveryProtocolCodec::magic_size()) == 0;
        }

        static bool is_logical_recovery_message(
                const std::vector<std::uint8_t>& binary_message) {
            return binary_message.size() >=
                       LogicalRecoveryProtocolCodec::magic_size() &&
                   std::memcmp(&binary_message[0],
                               LogicalRecoveryProtocolCodec::magic(),
                               LogicalRecoveryProtocolCodec::magic_size()) == 0;
        }

        std::vector<std::uint8_t> handle_pull(
                const std::vector<std::uint8_t>& binary_message) const {
            const PullRequest request =
                TransportMessageCodec::decode_pull_request(
                    binary_message, &m_bounds);
            detail::SnapshotReply reply(m_engine);
            auto encoded = TransportMessageCodec::encode_server_pull_response(
                reply.pull(request), &m_bounds);
            reply.issued();
            return encoded;
        }

        std::vector<std::uint8_t> handle_push(
                const std::vector<std::uint8_t>& binary_message) const {
            const PushRequest request =
                TransportMessageCodec::decode_push_request(
                    binary_message, &m_bounds);
            const PushResponse response = m_engine.handle_push(request);
            return TransportMessageCodec::encode_push_response(
                response, &m_bounds);
        }

        std::vector<std::uint8_t> handle_logical_delivery(
                const std::vector<std::uint8_t>& binary_message) const {
            const LogicalDeliveryProtocolCodec::MessageType type =
                LogicalDeliveryProtocolCodec::peek_message_type(
                    binary_message, &m_bounds);
            switch (type) {
                case LogicalDeliveryProtocolCodec::MessageType::HelloRequest:
                    LogicalDeliveryProtocolCodec::decode_hello_request(
                        binary_message, &m_bounds);
                    return LogicalDeliveryProtocolCodec::encode_hello(
                        m_engine.logical_delivery_hello(), &m_bounds);
                case LogicalDeliveryProtocolCodec::MessageType::Delivery:
                    throw std::runtime_error(
                        "receiver-bound logical delivery request required");
                case LogicalDeliveryProtocolCodec::MessageType::DeliveryRequest: {
                    const LogicalDeliveryRequest request =
                        LogicalDeliveryProtocolCodec::decode_delivery_request(
                            binary_message, &m_bounds);
                    return LogicalDeliveryProtocolCodec::encode_acknowledgement(
                        m_engine.apply_ordered_logical_delivery_request(
                            request, &m_bounds),
                        &m_bounds);
                }
                case LogicalDeliveryProtocolCodec::MessageType::Hello:
                case LogicalDeliveryProtocolCodec::MessageType::Acknowledgement:
                    throw std::runtime_error(
                        "WebSocket sync server received logical response message");
            }
            throw std::runtime_error("Unexpected logical delivery message type");
        }

        std::vector<std::uint8_t> handle_logical_recovery(
                const std::vector<std::uint8_t>& binary_message) const {
            const LogicalRecoveryProtocolCodec::MessageType type =
                LogicalRecoveryProtocolCodec::peek_message_type(
                    binary_message, &m_bounds);
            if (type != LogicalRecoveryProtocolCodec::MessageType::Request) {
                throw std::runtime_error(
                    "WebSocket sync server received logical recovery response message");
            }
            const LogicalRecoveryRequest request =
                LogicalRecoveryProtocolCodec::decode_request(binary_message, &m_bounds);
            detail::SnapshotReply reply(m_engine);
            auto encoded = LogicalRecoveryProtocolCodec::encode_response(
                reply.recover(request), &m_bounds);
            reply.issued();
            return encoded;
        }

        SyncEngine& m_engine;
        CodecBounds m_bounds;
    };

    /// \brief \c ISyncPeer implementation over an abstract WebSocket channel.
    /// \details Channel and codec failures propagate. A lost reply does not
    /// establish whether the destination committed.
    /// \thread_safety Serialize exchanges unless the channel provides correlation.
    /// The channel must allow concurrent cancellation.
    class WebSocketSyncPeer : public ISyncPeer {
    public:
        /// \brief Configure a peer over an existing channel.
        /// \param channel Borrowed channel; keep it alive until the peer and its calls are finished.
        /// \param bounds Default request and response codec limits, copied by value.
        explicit WebSocketSyncPeer(
                IWebSocketSyncChannel& channel,
                const CodecBounds& bounds = CodecBounds())
            : m_channel(channel), m_bounds(bounds) {}

        /// \brief Fetch one raw page or snapshot chunk.
        /// \param request Cursor or continuation and local cancellation token.
        /// \return Decoded response; a completed exchange may still contain a Sync error.
        PullResponse pull(const PullRequest& request) override {
            const std::vector<std::uint8_t> request_message =
                TransportMessageCodec::encode_pull_request(
                    request, &m_bounds);
            const std::vector<std::uint8_t> response_message =
                m_channel.exchange_binary(request_message,
                                          request.cancel_token);
            return TransportMessageCodec::decode_pull_response(
                response_message, &m_bounds);
        }

        /// \brief Submit raw changes to the destination.
        /// \param request Batches and local cancellation token.
        /// \return Decoded response; check application status before using the cursor.
        PushResponse push(const PushRequest& request) override {
            const std::vector<std::uint8_t> request_message =
                TransportMessageCodec::encode_push_request(
                    request, &m_bounds);
            const std::vector<std::uint8_t> response_message =
                m_channel.exchange_binary(request_message,
                                          request.cancel_token);
            return TransportMessageCodec::decode_push_response(
                response_message, &m_bounds);
        }

        /// \brief Query adapter support for logical delivery.
        /// \return True; use discovery to check the remote endpoint.
        bool supports_logical_delivery() const override {
            return true;
        }

        /// \brief Query adapter support for logical recovery.
        /// \return True, not a guarantee of snapshot availability.
        bool supports_logical_recovery() const override {
            return true;
        }

        /// \brief Fetch one logical-aware snapshot page without a caller token.
        /// \param request Initial request or continuation.
        /// \return Decoded source page or recovery failure.
        LogicalRecoveryResponse logical_recovery(
                const LogicalRecoveryRequest& request) override {
            return logical_recovery_with_cancel(request, nullptr);
        }

        /// \brief Exchange one logical recovery request.
        /// \param request Initial request or continuation.
        /// \param cancel_token Optional local cancellation signal; not sent to the source.
        /// \return Decoded source page or recovery failure.
        LogicalRecoveryResponse logical_recovery_with_cancel(
                const LogicalRecoveryRequest& request,
                const CancellationToken* cancel_token = nullptr) override {
            const CancellationToken token = cancel_token != nullptr
                ? *cancel_token
                : CancellationToken();
            return LogicalRecoveryProtocolCodec::decode_response(
                m_channel.exchange_binary(
                    LogicalRecoveryProtocolCodec::encode_request(request, &m_bounds),
                    token),
                &m_bounds);
        }

        /// \brief Discover the receiver without a caller token.
        /// \return Remote identity and logical delivery capabilities.
        LogicalDeliveryHello logical_delivery_hello() override {
            return logical_delivery_hello_with_cancel(nullptr);
        }

        /// \brief Discover the receiver with cooperative cancellation.
        /// \param cancel_token Optional local signal for this exchange.
        /// \return Remote identity and logical delivery capabilities.
        LogicalDeliveryHello logical_delivery_hello_with_cancel(
                const CancellationToken* cancel_token = nullptr) override {
            const CancellationToken token = cancel_token != nullptr
                ? *cancel_token
                : CancellationToken();
            return LogicalDeliveryProtocolCodec::decode_hello(
                m_channel.exchange_binary(
                    LogicalDeliveryProtocolCodec::encode_hello_request(
                        &m_bounds),
                    token),
                &m_bounds);
        }

        /// \brief Send an envelope without a receiver binding to a compatible legacy endpoint.
        /// \param envelope Original ordered frame.
        /// \param bounds Optional request encoding limits; peer limits still govern the reply.
        /// \return Decoded acknowledgement if supported by the endpoint.
        /// \warning The standard server rejects this form. Use deliver_ordered_logical_request().
        LogicalDeliveryAcknowledgement deliver_ordered_logical_delivery(
                const LogicalDeliveryEnvelope& envelope,
                const CodecBounds* bounds = nullptr) override {
            return deliver_ordered_logical_delivery_with_cancel(
                envelope, bounds, nullptr);
        }

        /// \brief Send a legacy envelope; the standard server requires a bound request instead.
        /// \param envelope Original ordered frame.
        /// \param bounds Optional request encoding limits.
        /// \param cancel_token Optional local cancellation signal.
        /// \return Decoded acknowledgement if the endpoint accepts this form.
        LogicalDeliveryAcknowledgement
        deliver_ordered_logical_delivery_with_cancel(
                const LogicalDeliveryEnvelope& envelope,
                const CodecBounds* bounds = nullptr,
                const CancellationToken* cancel_token = nullptr) override {
            return deliver_logical_message(
                LogicalDeliveryProtocolCodec::encode_delivery(
                    envelope, effective_logical_bounds(bounds)),
                cancel_token);
        }

        /// \brief Send a receiver-bound logical delivery.
        /// \param request Expected receiver, envelope and sender capabilities.
        /// \param bounds Optional request encoding limits; peer limits still govern the reply.
        /// \return Decoded acknowledgement. Validate its identity and frontier before cleanup.
        LogicalDeliveryAcknowledgement deliver_ordered_logical_request(
                const LogicalDeliveryRequest& request,
                const CodecBounds* bounds = nullptr) override {
            return deliver_ordered_logical_request_with_cancel(
                request, bounds, nullptr);
        }

        /// \brief Exchange a receiver-bound request with cooperative cancellation.
        /// \param request Expected receiver, envelope and sender capabilities.
        /// \param bounds Optional request encoding limits.
        /// \param cancel_token Optional local signal; interruption cannot undo a remote commit.
        /// \return Decoded acknowledgement or refusal.
        LogicalDeliveryAcknowledgement
        deliver_ordered_logical_request_with_cancel(
                const LogicalDeliveryRequest& request,
                const CodecBounds* bounds = nullptr,
                const CancellationToken* cancel_token = nullptr) override {
            return deliver_logical_message(
                LogicalDeliveryProtocolCodec::encode_delivery_request(
                    request, effective_logical_bounds(bounds)),
                cancel_token);
        }

        /// \brief Forward a best-effort cancellation request to the channel.
        void request_cancel() override {
            m_channel.request_cancel();
        }

        /// \brief Consult the channel after a failed exchange.
        /// \return Channel-specific retry advice, possibly unavailable.
        SyncTransportRetryHint last_retry_hint() const override {
            return m_channel.last_retry_hint();
        }

    private:
        const CodecBounds* effective_logical_bounds(
                const CodecBounds* bounds) const {
            return bounds != nullptr ? bounds : &m_bounds;
        }

        LogicalDeliveryAcknowledgement deliver_logical_message(
                const std::vector<std::uint8_t>& request_message,
                const CancellationToken* cancel_token) {
            const CancellationToken token = cancel_token != nullptr
                ? *cancel_token
                : CancellationToken();
            return LogicalDeliveryProtocolCodec::decode_acknowledgement(
                m_channel.exchange_binary(request_message, token),
                &m_bounds);
        }

        IWebSocketSyncChannel& m_channel;
        CodecBounds m_bounds;
    };

} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_TRANSPORT_WEBSOCKETTRANSPORT_HPP_INCLUDED
