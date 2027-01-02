#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_ENGINE_DIRECTSYNCPEER_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_ENGINE_DIRECTSYNCPEER_HPP_INCLUDED

/// \file engine/DirectSyncPeer.hpp
/// \brief In-process transport that forwards \c ISyncPeer calls to a remote
///        \c SyncEngine instance. Intended for tests; no serialization.

#include "ISyncPeer.hpp"
#include "SyncEngine.hpp"

namespace mdbxc {
namespace sync {

    /// \brief Non-owning \c ISyncPeer that delegates to another \c SyncEngine.
    /// \details The remote engine must outlive the peer. Useful for in-process
    /// integration tests of pull / push without a real transport layer.
    /// \thread_safety Calls execute on the caller's thread and inherit the engine's
    /// transaction and concurrency restrictions. There is no transport thread to interrupt.
    class DirectSyncPeer : public ISyncPeer {
    public:
        /// \brief Constructs a peer that forwards to \p remote.
        /// \pre \p remote must not be null.
        /// \param remote Borrowed engine; no connection or transaction is created here.
        explicit DirectSyncPeer(SyncEngine* remote) noexcept : m_remote(remote) {
            assert(m_remote != nullptr && "DirectSyncPeer: remote engine is null");
        }

        /// \brief Pull directly from the source without a wire codec.
        /// \param request Global cursor or snapshot page request, including its local token.
        /// \return Engine response; inspect its status before using any data.
        PullResponse pull(const PullRequest& request) override {
            assert(m_remote != nullptr);
            return m_remote->handle_pull(request);
        }

        /// \brief Apply raw batches through the destination engine.
        /// \param request Ordered batches and local cancellation token.
        /// \return Engine response with the committed progress or refusal.
        PushResponse push(const PushRequest& request) override {
            assert(m_remote != nullptr);
            return m_remote->handle_push(request);
        }

        /// \brief Query the adapter, not registration of any one scope.
        /// \return True; the direct peer exposes scoped calls.
        bool supports_selective_replication() const override {
            return true;
        }

        /// \brief Query the remote engine's selective protocol.
        /// \return Its database identity and selective capabilities.
        SelectiveReplicationHello selective_replication_hello() override {
            assert(m_remote != nullptr);
            return m_remote->selective_replication_hello();
        }

        /// \brief Read the additional scope-local log, not global history.
        /// \param request Scope identity, applied sequence and page limits.
        /// \return A bounded scoped page or refusal from the source.
        ScopedPullResponse scoped_pull(
                const ScopedPullRequest& request) override {
            assert(m_remote != nullptr);
            return m_remote->handle_scoped_pull(request);
        }

        /// \brief Apply one scoped page through the destination engine.
        /// \param request Scope descriptor and batches to apply.
        /// \return Scope-local progress or refusal, never a global acknowledgement.
        ScopedPushResponse scoped_push(
                const ScopedPushRequest& request) override {
            assert(m_remote != nullptr);
            return m_remote->handle_scoped_push(request);
        }

        /// \brief Query direct ordered delivery support.
        /// \return True; discover the actual engine features with logical_delivery_hello().
        bool supports_logical_delivery() const override {
            return true;
        }

        /// \brief Query direct logical recovery support.
        /// \return True; the engine still checks source eligibility.
        bool supports_logical_recovery() const override {
            return true;
        }

        /// \brief Request one logical-aware snapshot page without a cancellation token.
        /// \param request Initial recovery request or continuation.
        /// \return Source page or recovery failure.
        LogicalRecoveryResponse logical_recovery(
                const LogicalRecoveryRequest& request) override {
            return logical_recovery_with_cancel(request, nullptr);
        }

        /// \brief Forward recovery and cancellation to the source engine.
        /// \param request Initial recovery request or continuation.
        /// \param cancel_token Optional local token borrowed during the call.
        /// \return Source page or recovery failure.
        LogicalRecoveryResponse logical_recovery_with_cancel(
                const LogicalRecoveryRequest& request,
                const CancellationToken* cancel_token = nullptr) override {
            assert(m_remote != nullptr);
            return m_remote->handle_logical_recovery(request, cancel_token);
        }

        /// \brief Inspect the destination before building a receiver-bound request.
        /// \return Identity and features advertised by the engine.
        LogicalDeliveryHello logical_delivery_hello() override {
            return logical_delivery_hello_with_cancel(nullptr);
        }

        /// \brief Query the destination synchronously.
        /// \param cancel_token Ignored; direct discovery cannot be interrupted.
        /// \return Identity and features advertised by the engine.
        LogicalDeliveryHello logical_delivery_hello_with_cancel(
                const CancellationToken* cancel_token = nullptr) override {
            (void)cancel_token;
            assert(m_remote != nullptr);
            return m_remote->logical_delivery_hello();
        }

        /// \brief Apply an envelope in-process without negotiated sender capabilities.
        /// \param envelope Original ordered frame for the destination database.
        /// \param bounds Optional validation limits, borrowed for this call.
        /// \return Conservative acknowledgement from the destination.
        LogicalDeliveryAcknowledgement deliver_ordered_logical_delivery(
                const LogicalDeliveryEnvelope& envelope,
                const CodecBounds* bounds = nullptr) override {
            return deliver_ordered_logical_delivery_with_cancel(
                envelope, bounds, nullptr);
        }

        /// \brief Apply the compatibility envelope synchronously.
        /// \param envelope Original ordered frame for the destination database.
        /// \param bounds Optional validation limits.
        /// \param cancel_token Ignored; direct application cannot be interrupted here.
        /// \return Conservative acknowledgement from the destination.
        LogicalDeliveryAcknowledgement
        deliver_ordered_logical_delivery_with_cancel(
                const LogicalDeliveryEnvelope& envelope,
                const CodecBounds* bounds = nullptr,
                const CancellationToken* cancel_token = nullptr) override {
            (void)cancel_token;
            assert(m_remote != nullptr);
            return m_remote->apply_ordered_logical_delivery_envelope(
                envelope, bounds);
        }

        /// \brief Apply a receiver-bound request with sender capabilities.
        /// \param request Expected receiver, envelope and sender features.
        /// \param bounds Optional validation limits.
        /// \return Ordered acknowledgement or refusal from the destination.
        LogicalDeliveryAcknowledgement deliver_ordered_logical_request(
                const LogicalDeliveryRequest& request,
                const CodecBounds* bounds = nullptr) override {
            return deliver_ordered_logical_request_with_cancel(
                request, bounds, nullptr);
        }

        /// \brief Forward a receiver-bound request synchronously.
        /// \param request Expected receiver, envelope and sender features.
        /// \param bounds Optional validation limits.
        /// \param cancel_token Ignored; no cancellation or rollback is implied.
        /// \return Ordered acknowledgement or refusal from the destination.
        LogicalDeliveryAcknowledgement
        deliver_ordered_logical_request_with_cancel(
                const LogicalDeliveryRequest& request,
                const CodecBounds* bounds = nullptr,
                const CancellationToken* cancel_token = nullptr) override {
            (void)cancel_token;
            assert(m_remote != nullptr);
            return m_remote->apply_ordered_logical_delivery_request(
                request, bounds);
        }

    private:
        SyncEngine* m_remote;
    };

} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_ENGINE_DIRECTSYNCPEER_HPP_INCLUDED
