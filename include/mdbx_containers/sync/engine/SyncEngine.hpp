#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_ENGINE_SYNCENGINE_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_ENGINE_SYNCENGINE_HPP_INCLUDED

/// \file engine/SyncEngine.hpp
/// \brief Pull/push/apply coordinator for replication.
///
/// Lifecycle: call \c initialize_local_identity once per database, then drive
/// replication through \c handle_pull / \c handle_push / \c apply_batch.
/// \c handle_pull and \c handle_push open their own transactions on the
/// engine's \c Connection; \c apply_batch uses a caller-supplied write
/// transaction so multiple batches can be applied atomically.
///
/// Apply rules (v0.1):
///  - \c seq <= last_applied_seq: \c Skipped (redundant replay).
///  - \c seq == last_applied_seq + 1: \c Applied, ops applied in order.
///  - \c seq >  last_applied_seq + 1: \c Conflict (gap; caller must re-pull).
///  - incompatible persistent DBI flags: \c Conflict.
///
/// Self-origin batches are always \c Skipped (the receiver already has them).
///
/// Stores (MetaStore, ChangeLogStore, AppliedStore) are opened inside the
/// supplied transaction and are therefore valid only for its lifetime.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#if defined(MDBXC_TEST_LOGICAL_RECOVERY_MATERIALIZATION_CHECKPOINT)
#include <functional>
#endif
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <mdbx.h>

namespace mdbxc {
namespace sync {

    /// \brief Outcome of a single \c apply_batch call.
    enum class ApplyResult {
        Applied,  ///< Batch was applied to local DBIs.
        Skipped,  ///< Batch was redundant (seq <= last contiguous applied)
                  ///< or originated from the local node.
        Conflict, ///< Conflict detected; batch was not applied.
    };

    /// \brief More specific reason when \c ApplyResult::Conflict is returned.
    enum class ApplyConflictReason {
        None,                     ///< No conflict; result is not Conflict.
        SequenceGap,              ///< Batch seq is not last_applied_seq + 1.
        InconsistentBatchDbiFlags,///< One batch carries contradictory flags for one DBI.
        ExistingDbiFlagsMismatch, ///< Existing destination DBI rejects captured flags.
        ReservedDbiName,          ///< Incoming ChangeOp targets an internal DBI name.
        MissingLwwRevision,       ///< LWW operation lacks a non-empty source revision.
        UnsupportedLwwOperation,  ///< LWW accepts only raw put/delete without identity remapping.
        LwwPolicyDisabled,        ///< A registered LWW DBI requires LastWriterWins policy.
        UnexpectedLwwRevision,    ///< A normal DBI received source-version metadata.
        ReceiverModeConflict,     ///< Full-global and selective raw apply were mixed.
        PhysicalKeyMismatch,     ///< Destination stores a different comparison-equal key.
    };

    /// \brief Detailed result for callers that need conflict diagnostics.
    /// \details \c apply_batch() preserves the original compact API. New code
    /// can use \c apply_batch_ex() when it needs to distinguish retryable
    /// sequence gaps from schema/DBI incompatibilities.
    struct ApplyOutcome {
        /// \brief Compact apply result, matching \c apply_batch().
        ApplyResult          result = ApplyResult::Applied;

        /// \brief Specific reason when \c result is \c ApplyResult::Conflict.
        /// \details Remains \c ApplyConflictReason::None for \c Applied and
        /// \c Skipped outcomes.
        ApplyConflictReason  conflict_reason = ApplyConflictReason::None;

        /// \brief Origin of the incoming batch for all outcome kinds.
        NodeId               origin_node_id{};

        /// \brief Last contiguous seq for \c origin_node_id before apply.
        /// \details For \c SequenceGap this is the receiver-side seq that
        /// made \c batch_seq non-contiguous. For successful \c Applied
        /// outcomes this is updated to the applied \c batch_seq.
        std::uint64_t        last_applied_seq = 0;

        /// \brief Incoming batch seq for all outcome kinds.
        std::uint64_t        batch_seq = 0;

        /// \brief DBI name for DBI-related conflicts.
        /// \details Set for \c InconsistentBatchDbiFlags and
        /// \c ExistingDbiFlagsMismatch, and \c ReservedDbiName.
        std::string          dbi_name;

        /// \brief Previously seen flags for \c InconsistentBatchDbiFlags.
        /// \details Not used for \c ExistingDbiFlagsMismatch; use
        /// \c actual_dbi_flags when available.
        std::uint32_t        expected_dbi_flags = 0;

        /// \brief Incoming persistent DBI flags for DBI-related conflicts.
        std::uint32_t        incoming_dbi_flags = 0;

        /// \brief Whether \c actual_dbi_flags contains probed existing flags.
        /// \details Only meaningful for \c ExistingDbiFlagsMismatch.
        bool                 actual_dbi_flags_available = false;

        /// \brief Existing persistent DBI flags when probe succeeds.
        /// \details Valid only when \c actual_dbi_flags_available is true.
        std::uint32_t        actual_dbi_flags = 0;

        /// \brief MDBX error code that caused a DBI preflight mismatch.
        /// \details Currently set for \c ExistingDbiFlagsMismatch.
        int                  mdbx_error_code = MDBX_SUCCESS;
    };

    namespace detail { class SnapshotReply; }

    /// \brief Pull/push/apply coordinator bound to a single \c Connection.
    /// \details Initialise identity before starting the transport. The engine
    /// keeps the connection alive, not necessarily connected. Stop workers and
    /// drain requests before detaching adapters or closing the environment.
    /// Before an engine-owned transaction starts, finish any transaction on
    /// this connection in the calling thread. Native transaction arguments
    /// are borrowed for one call;
    /// use a live transaction of this environment, keep its owner alive, and
    /// roll back a supplied writer on failure. Admission and storage errors can
    /// propagate even from APIs returning protocol results.
    /// A cursor or delivery ACK records progress on one history. Neither proves
    /// shared history, freshness or readiness for failover. Establish a common
    /// baseline, verify continuity and check lag before declaring a replica Ready.
    /// \thread_safety Do not register adapters, reconfigure or tear down the
    /// engine during use. Do not share a transaction between threads.
    class SyncEngine : public ILogicalDeliveryOutbox {
        friend class detail::SnapshotReply;
        friend class SyncWorker;
        using PullOrigin = std::map<NodeId, std::uint64_t>::value_type;

        struct ApplyBinding {
            MDBX_dbi dbi = 0;
            bool builtin = false;
        };
        using ApplyCache = std::unordered_map<std::string, ApplyBinding>;

        struct FullSnapshotContinuation {
            std::size_t next_operation = 0u;
            std::uint64_t chunk_index = 0u;
        };

        struct MaterializationBudget {
            explicit MaterializationBudget(
                    const FullSnapshotExportOptions& options)
                : operations_left(options.max_materialized_operations),
                  bytes_left(options.max_materialized_bytes) {}

            void consume(std::uint64_t operations, std::uint64_t bytes,
                         const char* context) {
                if (operations > operations_left || bytes > bytes_left) {
                    throw std::length_error(context);
                }
                operations_left -= operations;
                bytes_left -= bytes;
            }

            std::uint64_t operations_left;
            std::uint64_t bytes_left;
        };

        class FullSnapshotCancelled : public std::runtime_error {
        public:
            FullSnapshotCancelled()
                : std::runtime_error("full snapshot materialization cancelled") {}
        };

        struct FullSnapshotSession {
            NodeId source_node_id{};
            DbId source_db_uuid{};
            NodeId requester{};
            std::string snapshot_id;
            SyncCursor source_tail;
            FullSnapshotScope replacement_scope =
                FullSnapshotScope::ManifestOnly;
            std::vector<FullSnapshotManifestEntry> manifest;
            std::vector<ChangeOp> operations;
            bool logical_recovery = false;
            LogicalRecoveryBaseline logical_recovery_baseline;
            std::map<std::string, FullSnapshotContinuation> continuations;
            std::chrono::steady_clock::time_point last_access;
            bool issued = false; // Protected by m_full_snapshot_mutex, like last_access.
            std::mutex mutex;
        };

        // Only a new start acquires a slot. Keep it through the adapter's
        // response construction. No cursor, reader or mutex escapes a call.
        class SnapshotStart {
        public:
            explicit SnapshotStart(SyncEngine& engine) : m_engine(engine) {}
            SnapshotStart(const SnapshotStart&) = delete;
            SnapshotStart& operator=(const SnapshotStart&) = delete;

            ~SnapshotStart() {
                if (!m_reserved && !m_unissued) return;
                std::lock_guard<std::mutex> lock(m_engine.m_full_snapshot_mutex);
                if (m_reserved) --m_engine.m_full_snapshot_creating;
                if (m_unissued) {
                    auto& active = m_engine.m_full_snapshot_sessions;
                    const auto it = active.find(m_unissued->snapshot_id);
                    if (it != active.end() && it->second == m_unissued) active.erase(it);
                }
            }

            void reserve_locked() {
                if (m_reserved || m_unissued)
                    throw std::logic_error("Snapshot start already in progress");
                ++m_engine.m_full_snapshot_creating;
                m_reserved = true;
            }

            bool publish_locked(const std::shared_ptr<FullSnapshotSession>& session, bool has_more) {
                auto& active = m_engine.m_full_snapshot_sessions;
                // A complete first page has no continuation to retain.
                if (!has_more) return active.find(session->snapshot_id) == active.end();
                if (!active.emplace(session->snapshot_id, session).second) return false;
                m_unissued = session;
                --m_engine.m_full_snapshot_creating;
                m_reserved = false;
                return true;
            }

            void issued() {
                if (!m_unissued) return;
                std::lock_guard<std::mutex> lock(m_engine.m_full_snapshot_mutex);
                m_unissued->last_access = std::chrono::steady_clock::now();
                m_unissued->issued = true;
                m_unissued.reset();
            }

        private:
            SyncEngine& m_engine;
            bool m_reserved = false;
            std::shared_ptr<FullSnapshotSession> m_unissued;
        };

        class FullSnapshotLogicalStateUnsupported : public std::runtime_error {
        public:
            explicit FullSnapshotLogicalStateUnsupported(
                    const std::string& message =
                        "complete full snapshot does not support persistent logical-sync state")
                : std::runtime_error(message) {}
        };

        class FullSnapshotVersionedDbiUnsupported : public std::runtime_error {
        public:
            explicit FullSnapshotVersionedDbiUnsupported(
                    const std::string& dbi_name)
                : std::runtime_error(
                    "full snapshot does not support registered versioned DBI: " +
                    dbi_name) {}
        };

        struct FullSnapshotImportSession {
            enum class ReplacementState {
                NotSeen,
                Cleared,
                ReceivingPuts
            };

            NodeId source_node_id{};
            DbId source_db_uuid{};
            std::string snapshot_id;
            SyncCursor source_tail;
            FullSnapshotScope replacement_scope =
                FullSnapshotScope::ManifestOnly;
            std::uint32_t manifest_version = 0u;
            std::vector<FullSnapshotManifestEntry> manifest;
            std::uint64_t next_chunk_index = 0u;
            std::string continuation;
            std::uint64_t staged_bytes = 0u;
            std::vector<ChangeOp> operations;
            std::map<std::string, ReplacementState> replacement_state;
            bool logical_recovery = false;
        };

    public:
        /// \brief Constructs an engine bound to \p conn.
        /// \param conn Shared connection that owns the env and stores.
        /// \param policy Raw apply policy (default: \c ConflictPolicy::Reject).
        /// \param full_snapshot_options Source scope and resource limits for
        ///        explicit snapshot export. The default does not enable export.
        /// \throws std::invalid_argument For a null connection or invalid export options.
        /// \throws MdbxException If the connection uses checked storage.
        explicit SyncEngine(std::shared_ptr<Connection> conn,
                            ConflictPolicy policy = ConflictPolicy::Reject,
                            const FullSnapshotExportOptions&
                                full_snapshot_options =
                                    FullSnapshotExportOptions())
            : m_conn(std::move(conn)),
              m_policy(policy),
              m_full_snapshot_options(full_snapshot_options) {
            validate_full_snapshot_export_options(m_full_snapshot_options);
            if (!m_conn) throw std::invalid_argument("SyncEngine requires a connection");
            // An engine may be constructed before connect(). Do not let a
            // later connect/reconnect switch this object to checked storage.
            m_conn->require_unchecked_sync();
        }

        /// \brief Initialises the local \c node_id and \c db_uuid.
        /// \param node_id Stable 16-byte identifier for this node.
        /// \param db_uuid Stable 16-byte identifier for the replicated database.
        /// \throws std::logic_error If either stored nonzero identifier differs.
        /// \note Assign distinct node identities to independent writers. Reusing an
        /// identity on a restored copy does not verify its history.
        void initialize_local_identity(const NodeId& node_id,
                                      const NodeId& db_uuid) {
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            MetaStore meta(m_conn->env_handle());
            meta.open(txn.handle());
            initialize_system_stores(txn.handle());
            const NodeId existing_node = meta.get_node_id(txn.handle());
            const NodeId zero{};
            if (compare_node_id(existing_node, zero) != 0 &&
                compare_node_id(existing_node, node_id) != 0) {
                throw std::logic_error(
                    "SyncEngine already initialised with a different node_id");
            }
            const NodeId existing_db = meta.get_db_uuid(txn.handle());
            if (compare_node_id(existing_db, zero) != 0 &&
                compare_node_id(existing_db, db_uuid) != 0) {
                throw std::logic_error(
                    "SyncEngine already initialised with a different db_uuid");
            }
            meta.set_node_id(txn.handle(), node_id);
            meta.set_db_uuid(txn.handle(), db_uuid);
            meta.set_schema_version(txn.handle(), meta_schema_version());
            txn.commit();
        }

        /// \brief Returns the local \c node_id.
        /// \return Stored node identifier, or zero when unset in the metadata store.
        NodeId local_node_id() const {
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            MetaStore meta(m_conn->env_handle());
            meta.open(txn.handle());
            return meta.get_node_id(txn.handle());
        }

        /// \brief Returns the database \c db_uuid.
        /// \return Stored database identifier, or zero when unset in the metadata store.
        NodeId db_uuid() const {
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            return read_db_uuid(txn.handle());
        }

        /// \brief Registers or verifies one immutable selective replication scope.
        /// \param descriptor Scope identity, designated writer, and canonical DBI manifest.
        /// \details Registration persists the descriptor and the DBI ownership
        /// index atomically. A scoped DBI can have only one descriptor. Local
        /// table writes require a \c ThreadLocalChangeAccumulator (or another
        /// sink that explicitly supports selective scope capture); a
        /// non-designated origin fails closed before commit.
        /// \throws std::invalid_argument For malformed descriptors or unsupported flags.
        /// \throws std::logic_error For incompatible DBI ownership, layout, or a new
        /// writer scope requiring an existing-data baseline.
        void register_selective_replication_scope(
                const SelectiveReplicationDescriptor& descriptor) {
            SelectiveReplicationStore::validate_descriptor_for_registration(
                descriptor);
            for (std::size_t i = 0; i < descriptor.manifest.size(); ++i) {
                const std::uint32_t flags = descriptor.manifest[i].dbi_flags();
                if (flags != persistent_dbi_flags(flags)) {
                    throw std::invalid_argument(
                        "selective replication descriptor has unsupported DBI flags");
                }
            }
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            initialize_system_stores(txn.handle());
            for (std::size_t i = 0; i < descriptor.manifest.size(); ++i) {
                const SelectiveReplicationDbi& dbi = descriptor.manifest[i];
                if (m_conn->is_sync_versioned_dbi(txn.handle(), dbi.dbi_name()) ||
                    m_conn->is_sync_logical_dbi(txn.handle(), dbi.dbi_name())) {
                    throw std::logic_error(
                        "selective replication DBI is already owned by logical sync");
                }
                std::uint32_t actual_flags = 0u;
                if (read_existing_user_dbi_flags(
                        txn.handle(), dbi.dbi_name(), actual_flags) &&
                    actual_flags != dbi.dbi_flags()) {
                    throw std::logic_error(
                        "selective replication descriptor DBI flags mismatch");
                }
            }
            SelectiveReplicationStore scopes(m_conn->env_handle());
            scopes.open(txn.handle());
            SelectiveReplicationDescriptor existing;
            const bool new_scope =
                !scopes.get(txn.handle(), descriptor.scope_id, existing);
            scopes.register_or_verify(txn.handle(), descriptor);
            if (new_scope) {
                MetaStore meta(m_conn->env_handle());
                meta.open(txn.handle());
                if (compare_node_id(meta.get_node_id(txn.handle()),
                                    descriptor.designated_writer_origin) == 0) {
                    for (std::size_t i = 0u;
                         i < descriptor.manifest.size(); ++i) {
                        const std::string& dbi_name =
                            descriptor.manifest[i].dbi_name();
                        if (existing_user_dbi_has_entries(
                                txn.handle(), dbi_name)) {
                            throw std::logic_error(
                                "selective replication scope over existing DBI data "
                                "requires a scoped baseline: " + dbi_name);
                        }
                    }
                }
            }
            txn.commit();
        }

        /// \brief Returns the conflict resolution policy.
        /// \return The raw policy selected at construction.
        ConflictPolicy policy() const noexcept { return m_policy; }

        /// \brief Configures full snapshot export on the source.
        /// \details An empty manifest disables only \c ManifestOnly export.
        /// \c CompleteUserDatabase enumerates named user DBIs and requires an empty
        /// configured manifest. Reconfiguration invalidates all in-memory sessions;
        /// do not change options while an export is in progress.
        /// \param options New scope, manifest and session limits.
        /// \throws std::invalid_argument For incompatible scope and manifest, invalid
        /// entries or invalid limits on an enabled export.
        void set_full_snapshot_export_options(
                const FullSnapshotExportOptions& options) {
            validate_full_snapshot_export_options(options);
            std::lock_guard<std::mutex> lock(m_full_snapshot_mutex);
            m_full_snapshot_options = options;
            m_full_snapshot_sessions.clear();
        }

        /// \brief Replaces bounds and the durability policy for full import staging.
        /// \details Reconfiguration discards an active in-process import.
        /// Disabling durable staging also abandons any persisted import.
        /// A newly constructed engine keeps a pre-existing durable session so
        /// the caller can enable the same option before asking for its resume.
        /// \param options New staging limits and complete raw import persistence policy.
        /// \throws std::invalid_argument If either staging limit is zero.
        void set_full_snapshot_import_options(
                const FullSnapshotImportOptions& options) {
            validate_full_snapshot_import_options(options);
            std::lock_guard<std::mutex> lock(m_full_snapshot_import_mutex);
            const bool had_active_session =
                static_cast<bool>(m_full_snapshot_import_session);
            const bool disabling_persisted_staging =
                m_full_snapshot_import_options.persist_complete_staging &&
                !options.persist_complete_staging;
            m_full_snapshot_import_options = options;
            m_full_snapshot_import_session.reset();
            if (had_active_session || disabling_persisted_staging) {
                discard_persisted_full_snapshot_import_locked();
            }
        }

        /// \brief Discards an incomplete full snapshot import.
        /// \details No user-DBI mutation has occurred before a snapshot final
        /// page, so this is safe after cancellation, transport failure, or a
        /// worker restart. It never alters durable replication metadata.
        /// \throws MdbxException On a storage failure clearing durable staging.
        void discard_full_snapshot_import() {
            std::lock_guard<std::mutex> lock(m_full_snapshot_import_mutex);
            m_full_snapshot_import_session.reset();
            discard_persisted_full_snapshot_import_locked();
        }

        /// \brief Returns the continuation for a durable complete import.
        /// \details A returned continuation is valid only while the source
        /// retains its snapshot session. Call \c discard_full_snapshot_import()
        /// before starting a new session after the source expires it.
        /// \return Owned progress with availability set only for a resumable raw
        /// complete import. Logical recovery cannot resume through this API.
        FullSnapshotImportResume full_snapshot_import_resume() {
            std::lock_guard<std::mutex> lock(m_full_snapshot_import_mutex);
            FullSnapshotImportResume out;
            if (!m_full_snapshot_import_options.persist_complete_staging) {
                return out;
            }
            restore_persisted_full_snapshot_import_locked();
            if (!m_full_snapshot_import_session) return out;
            const FullSnapshotImportSession& session =
                *m_full_snapshot_import_session;
            if (session.logical_recovery ||
                session.replacement_scope !=
                    FullSnapshotScope::CompleteUserDatabase ||
                session.next_chunk_index == 0u || session.continuation.empty()) {
                return out;
            }
            out.available = true;
            out.snapshot_id = session.snapshot_id;
            out.continuation = session.continuation;
            out.next_chunk_index = session.next_chunk_index;
            return out;
        }

        /// \brief Read the current complete-import persistence policy.
        /// \return True when durable staging is enabled, even if no session exists. Use
        ///      full_snapshot_import_resume() for actual progress.
        /// \thread_safety Thread-safe.
        bool persists_complete_full_snapshot_staging() const {
            std::lock_guard<std::mutex> lock(m_full_snapshot_import_mutex);
            return m_full_snapshot_import_options.persist_complete_staging;
        }

        /// \brief Stages or atomically applies one full snapshot chunk.
        /// \details Every page is validated against immutable metadata from
        /// page zero. No destination user DBI changes before the final page;
        /// that page verifies a fresh manifest target and applies the complete
        /// staged plan in one write transaction. \c ManifestOnly replaces only
        /// its manifest DBIs and leaves global raw-sync progress unchanged.
        /// \c CompleteUserDatabase replaces the complete named-user-DBI
        /// inventory and bootstraps the applied cursor from its source tail.
        /// Neither scope may overwrite a destination with persistent logical state.
        /// \param chunk Raw snapshot chunk, starting with page zero.
        /// \return Import progress; only the final successful commit reports completion.
        /// \throws std::logic_error If the target is not fresh or the page is incompatible.
        FullSnapshotImportResult apply_full_snapshot_chunk(
                const FullSnapshotChunk& chunk) {
            return apply_raw_snapshot_chunk(chunk, false);
        }

    private:
        FullSnapshotImportResult apply_raw_snapshot_chunk(
                const FullSnapshotChunk& chunk, bool record_baseline) {
            FullSnapshotCodec::validate(chunk);
            FullSnapshotImportResult result;
            Connection::SyncApplyNotification notification;
            bool notification_ready = false;
            {
                std::lock_guard<std::mutex> lock(
                    m_full_snapshot_import_mutex);
                try {
                    result = apply_full_snapshot_chunk_locked(
                        chunk, nullptr, false, notification, notification_ready,
                        record_baseline);
                } catch (...) {
                    m_full_snapshot_import_session.reset();
                    throw;
                }
            }
            if (result.completed && notification_ready) {
                m_conn->notify_sync_apply_observers(notification);
            }
            return result;
        }

    public:
        /// \brief Stages or atomically applies one logical-aware recovery page.
        /// \details The final page carries its immutable logical baseline. The
        /// user-DBI replacement and logical schema/replay/order state commit in
        /// the same MDBX transaction; malformed metadata therefore leaves the
        /// destination unchanged.
        /// \param chunk Next logical recovery page, starting with page zero.
        /// \param baseline Borrowed baseline, required on the final page and absent otherwise.
        /// \return Staging progress or completion after commit. Staging is in memory.
        /// \throws std::invalid_argument If the baseline accompanies the wrong page or is missing.
        /// \throws std::logic_error For an incompatible session or non-fresh target.
        FullSnapshotImportResult apply_logical_recovery_chunk(
                const FullSnapshotChunk& chunk,
                const LogicalRecoveryBaseline* baseline = nullptr) {
            FullSnapshotCodec::validate(chunk);
            if (chunk.replacement_scope != FullSnapshotScope::CompleteUserDatabase) {
                throw std::invalid_argument("logical recovery requires CompleteUserDatabase");
            }
            if (chunk.has_more ? baseline != nullptr : baseline == nullptr) {
                throw std::invalid_argument(
                    "logical recovery baseline must accompany only the final page");
            }
            FullSnapshotImportResult result;
            Connection::SyncApplyNotification notification;
            bool notification_ready = false;
            {
                std::lock_guard<std::mutex> lock(
                    m_full_snapshot_import_mutex);
                try {
                    result = apply_full_snapshot_chunk_locked(
                        chunk, baseline, true, notification, notification_ready);
                } catch (...) {
                    m_full_snapshot_import_session.reset();
                    throw;
                }
            }
            if (result.completed && notification_ready) {
                m_conn->notify_sync_apply_observers(notification);
            }
            return result;
        }

        /// \brief Serves one page of the explicit logical-aware recovery path.
        /// \details This does not alter raw \c handle_pull semantics. It is a
        /// distinct API so only a peer that opted into logical recovery can
        /// receive a CompleteUserDatabase baseline from a logical source.
        /// \param request Database and requester identities, continuation and page limits.
        /// \param cancel_token Optional borrowed cancellation signal for this call.
        /// \return Owned page with baseline only on final success, or a protocol error.
        LogicalRecoveryResponse handle_logical_recovery(
                const LogicalRecoveryRequest& request,
                const CancellationToken* cancel_token = nullptr) {
            SnapshotStart start(*this);
            auto response = logical_reply(request, cancel_token, start);
            start.issued();
            return response;
        }

    private:
        LogicalRecoveryResponse logical_reply(const LogicalRecoveryRequest& request,
                                              const CancellationToken* cancel_token, SnapshotStart& start) {
            if (!db_id_matches(request.db_id)) {
                LogicalRecoveryResponse mismatch;
                mismatch.ok = false;
                mismatch.error = "db_id mismatch";
                mismatch.error_code = SyncResponseErrorCode::DbIdMismatch;
                return mismatch;
            }
            if (cancel_token != nullptr &&
                cancel_token->is_cancellation_requested()) {
                LogicalRecoveryResponse cancelled;
                cancelled.ok = false;
                cancelled.error = "logical recovery cancelled";
                cancelled.error_retryable = true;
                return cancelled;
            }
            PullRequest snapshot_request;
            snapshot_request.requester = request.requester;
            snapshot_request.db_id = request.db_id;
            snapshot_request.request_full_snapshot = true;
            snapshot_request.full_snapshot_id = request.snapshot_id;
            snapshot_request.full_snapshot_continuation = request.continuation;
            snapshot_request.max_bytes = request.max_bytes;
            snapshot_request.max_single_batch_bytes =
                request.max_single_batch_bytes;

            LogicalRecoveryBaseline baseline;
            PullResponse snapshot_response = handle_full_snapshot_pull(
                snapshot_request, start, true, &baseline, cancel_token);
            LogicalRecoveryResponse out;
            out.ok = snapshot_response.ok;
            out.has_more = snapshot_response.has_more;
            out.error = snapshot_response.error;
            out.error_code = snapshot_response.error_code;
            out.error_retryable = snapshot_response.error_retryable;
            if (snapshot_response.ok) {
                out.snapshot_chunk = std::move(snapshot_response.snapshot_chunk);
                out.has_baseline = !snapshot_response.has_more;
                if (out.has_baseline) {
                    out.baseline = std::move(baseline);
                }
            }
            return out;
        }

    public:
#if defined(MDBXC_TEST_LOGICAL_RECOVERY_MATERIALIZATION_CHECKPOINT)
        /// \brief Installs a test-only barrier before logical recovery scans.
        void set_logical_recovery_materialization_checkpoint_for_testing(
                const std::function<void()>& checkpoint) {
            m_logical_recovery_materialization_checkpoint = checkpoint;
        }

        /// \brief Removes the test-only logical recovery barrier.
        void clear_logical_recovery_materialization_checkpoint_for_testing() {
            m_logical_recovery_materialization_checkpoint = std::function<void()>();
        }
#endif

        /// \brief Registers or verifies a persistent logical table schema.
        /// \details This is the normal lifecycle entry point for application
        /// logical schema markers. It opens the sync system DBIs and commits
        /// the schema registry update atomically. Direct
        /// \c SchemaRegistryStore usage remains available for tests,
        /// migrations, and repair utilities that already own a transaction.
        /// \param schema_id Stable logical table identifier.
        /// \param record Expected persistent schema marker.
        /// \throws std::invalid_argument If the identifier or marker is malformed.
        /// \throws std::runtime_error If an existing marker differs.
        void register_logical_schema(const std::string& schema_id,
                                     const LogicalSchemaRecord& record) {
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            initialize_system_stores(txn.handle());
            SchemaRegistryStore schemas(m_conn->env_handle());
            schemas.register_or_verify(txn.handle(), schema_id, record);
            txn.commit();
        }

        /// \brief Initializes fresh adapter storage or verifies marked storage.
        /// \details Adapters with auxiliary DBIs override
        /// \c ILogicalTableAdapter::initialize_storage() and
        /// \c ILogicalTableAdapter::verify_storage(). Fresh setup and the
        /// persistent marker belong to one transaction. Existing markers only
        /// verify their storage, so an apply path never treats missing
        /// auxiliary state as empty.
        /// \param adapter Borrowed storage implementation; this does not register it for apply.
        /// \param record Persistent marker for the adapter's kind and version.
        /// \throws std::invalid_argument If the schema reference is incomplete or incompatible.
        /// \throws std::runtime_error If the stored marker fails verification.
        void initialize_logical_adapter_schema(
                const ILogicalTableAdapter& adapter,
                const LogicalSchemaRecord& record) {
            const LogicalSchemaRef ref = adapter.schema_ref();
            if (!is_logical_schema_ref_complete(ref) ||
                record.kind != ref.kind ||
                record.schema_version != ref.schema_version) {
                throw std::invalid_argument(
                    "Logical adapter schema marker does not match adapter");
            }
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            initialize_system_stores(txn.handle());
            SchemaRegistryStore schemas(m_conn->env_handle());
            LogicalSchemaRecord existing;
            if (schemas.get(txn.handle(), ref.schema_id, existing)) {
                // An existing marker describes durable layout. Verify it first
                // and never recreate an auxiliary DBI as implicit recovery.
                schemas.register_or_verify(txn.handle(), ref.schema_id, record);
                adapter.verify_storage(txn.handle());
            } else {
                adapter.initialize_storage(txn.handle());
                schemas.register_or_verify(txn.handle(), ref.schema_id, record);
            }
            const LogicalApplyResult marker_result =
                validate_logical_adapter_marker(
                    txn.handle(), m_conn->env_handle(), adapter);
            if (!marker_result.ok) {
                throw std::runtime_error(marker_result.error);
            }
            txn.commit();
        }

        /// \brief Binds a KeyMultiValue logical adapter to automatic capture.
        /// \details Ordinary supported \c KeyMultiValueTable mutations are
        /// captured into the receiver-neutral logical journal at transaction
        /// commit. The durable binding records \p destination and the schema
        /// reference; delivery receivers are selected later by
        /// \c materialize_logical_journal().
        /// \note The connection owns the installed typed capture object; the
        /// adapter itself is used only while creating that object.
        /// The binding commits before attachment; an attachment error does not undo it.
        /// \tparam KeyMultiValueAdapterT Typed adapter supporting automatic capture.
        /// \param adapter Borrowed schema-v3 adapter for the primary DBI.
        /// \param destination Logical database for journal entries.
        /// \param record Persistent marker matching this adapter.
        /// \throws std::invalid_argument For the wrong schema kind or version.
        /// \throws std::runtime_error If marker verification fails.
        template<class KeyMultiValueAdapterT>
        void bind_key_multi_value_logical_capture(
                const KeyMultiValueAdapterT& adapter,
                const DbId& destination,
                const LogicalSchemaRecord& record) {
            const LogicalSchemaRef ref = adapter.schema_ref();
            if (ref.kind != LogicalTableKind::KeyMultiValue ||
                ref.schema_version != 3u ||
                !is_logical_schema_ref_complete(ref) ||
                record.kind != ref.kind ||
                record.schema_version != ref.schema_version) {
                throw std::invalid_argument(
                    "automatic KeyMultiValue capture requires schema version 3");
            }
            {
                auto txn = m_conn->transaction(TransactionMode::WRITABLE);
                initialize_system_stores(txn.handle());
                SchemaRegistryStore schemas(m_conn->env_handle());
                LogicalSchemaRecord existing;
                if (schemas.get(txn.handle(), ref.schema_id, existing)) {
                    schemas.register_or_verify(txn.handle(), ref.schema_id, record);
                    adapter.verify_storage(txn.handle());
                } else {
                    adapter.initialize_storage(txn.handle());
                    schemas.register_or_verify(txn.handle(), ref.schema_id, record);
                }
                const LogicalApplyResult marker_result =
                    validate_logical_adapter_marker(
                        txn.handle(), m_conn->env_handle(), adapter);
                if (!marker_result.ok) {
                    throw std::runtime_error(marker_result.error);
                }
                LogicalDbiBindingStore bindings(m_conn->env_handle());
                bindings.register_or_verify(txn.handle(), adapter.primary_dbi(),
                                            destination, ref);
                txn.commit();
            }
            m_conn->attach_logical_dbi_capture(
                adapter.make_automatic_capture(destination));
        }

        /// \brief Binds a schema-v1 ordered adapter to automatic capture.
        /// \details Ordinary append-only \c KeyOrderedMultiValueTable writes
        /// are journaled without selecting a receiver. The persistent marker
        /// must designate this local node as the ordered authoritative origin;
        /// destructive operations remain unavailable on the bound DBI.
        /// The binding commits before the connection takes ownership of the capture.
        /// \tparam KeyOrderedMultiValueAdapterT Ordered adapter supporting automatic capture.
        /// \param adapter Borrowed schema-v1 adapter for the primary DBI.
        /// \param destination Logical database for journal entries.
        /// \param record Persistent marker naming the authoritative origin.
        /// \throws std::invalid_argument For the wrong schema kind or version.
        /// \throws std::runtime_error If marker or origin verification fails.
        template<class KeyOrderedMultiValueAdapterT>
        void bind_key_ordered_multi_value_logical_capture(
                const KeyOrderedMultiValueAdapterT& adapter,
                const DbId& destination,
                const LogicalSchemaRecord& record) {
            const LogicalSchemaRef ref = adapter.schema_ref();
            if (ref.kind != LogicalTableKind::KeyOrderedMultiValue ||
                ref.schema_version != 1u ||
                !is_logical_schema_ref_complete(ref) ||
                record.kind != ref.kind ||
                record.schema_version != ref.schema_version) {
                throw std::invalid_argument(
                    "automatic KeyOrderedMultiValue capture requires schema version 1");
            }
            {
                auto txn = m_conn->transaction(TransactionMode::WRITABLE);
                initialize_system_stores(txn.handle());
                SchemaRegistryStore schemas(m_conn->env_handle());
                LogicalSchemaRecord existing;
                if (schemas.get(txn.handle(), ref.schema_id, existing)) {
                    schemas.register_or_verify(txn.handle(), ref.schema_id, record);
                    adapter.verify_storage(txn.handle());
                } else {
                    adapter.initialize_storage(txn.handle());
                    schemas.register_or_verify(txn.handle(), ref.schema_id, record);
                }
                const LogicalApplyResult marker_result =
                    validate_ordered_logical_adapter_origin(
                        txn.handle(), m_conn->env_handle(), adapter);
                if (!marker_result.ok) {
                    throw std::runtime_error(marker_result.error);
                }
                LogicalDbiBindingStore bindings(m_conn->env_handle());
                bindings.register_or_verify(txn.handle(), adapter.primary_dbi(),
                                            destination, ref);
                txn.commit();
            }
            m_conn->attach_logical_dbi_capture(
                adapter.make_automatic_capture(destination));
        }

        /// \brief Migrates an existing persistent logical table schema marker.
        /// \details This is an explicit marker lifecycle operation. It does
        /// not migrate user table contents or changelog data. The current
        /// marker must match \p expected_existing exactly unless it already
        /// equals \p replacement, making retries idempotent.
        /// \param schema_id Existing logical table identifier.
        /// \param expected_existing Marker required before migration.
        /// \param replacement Desired marker after migration.
        /// \throws std::runtime_error If the current marker is missing or matches neither record.
        void migrate_logical_schema(
                const std::string& schema_id,
                const LogicalSchemaRecord& expected_existing,
                const LogicalSchemaRecord& replacement) {
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            initialize_system_stores(txn.handle());
            SchemaRegistryStore schemas(m_conn->env_handle());
            schemas.migrate_or_verify(txn.handle(), schema_id,
                                      expected_existing, replacement);
            txn.commit();
        }

        /// \brief Registers a logical table adapter for engine-owned apply.
        /// \details Registration is a lifecycle operation and is not
        /// synchronized with concurrent \c apply_logical_changes() calls.
        /// \param adapter Borrowed adapter. Keep it alive until unregistered or engine
        /// destruction and until all calls using it have returned.
        /// \throws std::invalid_argument For an incomplete reference or duplicate schema id.
        void register_logical_adapter(ILogicalTableAdapter& adapter) {
            m_logical_registry.register_adapter(&adapter);
        }

        /// \brief Removes a logical table adapter by schema id.
        /// \param schema_id Identifier of the registered adapter.
        /// \return True if removed. Neither the adapter nor its persistent marker is deleted.
        bool unregister_logical_adapter(const std::string& schema_id) {
            return m_logical_registry.unregister_adapter(schema_id);
        }

        /// \brief Returns the number of registered logical table adapters.
        /// \return In-memory adapter count, independent of stored schema markers.
        std::size_t logical_adapter_count() const {
            return m_logical_registry.size();
        }

        /// \brief Applies logical table changes in an engine-owned write txn.
        /// \details Raw handle_push() does not invoke this API. Unknown schemas
        /// fail closed. All preflights run before the first adapter mutation;
        /// validation and apply failures roll back the writer.
        /// \param changes Ordered changes for registered schemas, borrowed for this call.
        /// \return Success on commit or empty input, otherwise a validation or apply failure.
        /// \throws MdbxException If the write transaction cannot commit.
        LogicalApplyResult apply_logical_changes(
                const std::vector<LogicalChange>& changes) {
            if (changes.empty()) {
                return LogicalApplyResult::success();
            }

            std::vector<std::string> affected_dbi_names;
            collect_logical_affected_dbis(changes, affected_dbi_names);

            Connection::SyncApplyNotification notification;
            LogicalApplyResult result;
            {
                const Connection::SyncApplyWriteGuard sync_apply_guard =
                    m_conn->sync_apply_write_guard();
                auto txn = m_conn->transaction(TransactionMode::WRITABLE);
                result = validate_logical_schema_markers(
                    txn.handle(), changes);
                if (result.ok) {
                    Connection::SyncCaptureSuppressionScope suppress_capture(
                        *m_conn, txn.handle());
                    Connection::LogicalDbiApplySuppressionScope
                        suppress_logical_capture(*m_conn, txn.handle());
                    result = m_logical_registry.preflight_then_apply(
                        txn.handle(), changes, false);
                }
                if (!result.ok) {
                    txn.rollback();
                    return result;
                }
                txn.commit();
                try {
                    notification =
                        m_conn->mark_sync_apply_committed(
                            1u, changes.size(), affected_dbi_names);
                } catch (...) {
                    return result;
                }
            }
            m_conn->notify_sync_apply_observers(notification);
            return result;
        }

        /// \brief Applies a decoded logical change frame.
        /// \details This helper is an explicit logical sync path. Raw
        /// pull/push transport DTOs remain raw-DBI only.
        /// \param frame Decoded changes without a delivery identity.
        /// \return Result of applying all changes together, without replay deduplication.
        LogicalApplyResult apply_logical_frame(
                const LogicalChangeFrame& frame) {
            return apply_logical_changes(frame.changes);
        }

        /// \brief Decodes and applies a logical change frame.
        /// \details Malformed frame bytes fail closed as a logical apply
        /// failure before any adapter preflight or physical mutation.
        /// \param encoded Borrowed frame bytes, not a delivery envelope.
        /// \param bounds Optional borrowed codec limits.
        /// \return Apply result, including decode and apply exceptions reported as failures.
        LogicalApplyResult apply_logical_frame_bytes(
                const std::vector<std::uint8_t>& encoded,
                const CodecBounds* bounds = nullptr) {
            LogicalChangeFrame frame;
            try {
                frame = LogicalChangeFrameCodec::decode(encoded, bounds);
            } catch (const std::exception& e) {
                return LogicalApplyResult::failure(
                    std::string("Logical change frame decode failed: ") +
                    e.what());
            } catch (...) {
                return LogicalApplyResult::failure(
                    "Logical change frame decode failed");
            }

            try {
                return apply_logical_frame(frame);
            } catch (const std::exception& e) {
                return LogicalApplyResult::failure(
                    std::string("Logical change frame apply failed: ") +
                    e.what());
            } catch (...) {
                return LogicalApplyResult::failure(
                    "Logical change frame apply failed");
            }
        }

        /// \brief Applies a logical delivery envelope with atomic replay dedup.
        /// \details The envelope destination must match this engine's
        /// \c db_uuid. Envelopes whose origin is this engine's local
        /// \c node_id are treated as successful loopback no-ops before marker
        /// insertion. The delivery marker is written in the same MDBX write
        /// transaction as adapter mutations, so a failed apply rolls back both
        /// data and replay identity. Re-delivery of an already committed
        /// envelope is treated as a successful no-op.
        /// \param envelope Unordered delivery for this database.
        /// \param bounds Optional borrowed codec limits.
        /// \return Success on commit or a no-op, otherwise a validation or apply failure.
        /// \throws MdbxException If the write transaction cannot commit.
        LogicalApplyResult apply_logical_delivery_envelope(
                const LogicalDeliveryEnvelope& envelope,
                const CodecBounds* bounds = nullptr) {
            try {
                validate_logical_delivery_envelope(envelope, bounds);
            } catch (const std::exception& e) {
                return LogicalApplyResult::failure(
                    e.what());
            } catch (...) {
                return LogicalApplyResult::failure(
                    "Logical delivery envelope validation failed");
            }

            const std::vector<LogicalChange>& changes =
                envelope.frame.changes;
            std::vector<std::string> affected_dbi_names;

            Connection::SyncApplyNotification notification;
            LogicalApplyResult result;
            bool notify = false;
            {
                const Connection::SyncApplyWriteGuard sync_apply_guard =
                    m_conn->sync_apply_write_guard();
                auto txn = m_conn->transaction(TransactionMode::WRITABLE);

                MetaStore meta(m_conn->env_handle());
                LogicalDeliveryStore delivery(m_conn->env_handle());
                meta.open(txn.handle());
                delivery.open(txn.handle());

                const DbId local_db_uuid = meta.get_db_uuid(txn.handle());
                const NodeId local_node_id = meta.get_node_id(txn.handle());
                if (compare_node_id(local_db_uuid,
                                    envelope.destination_db_uuid) != 0) {
                    txn.rollback();
                    return LogicalApplyResult::failure(
                        "Logical delivery envelope destination db_uuid "
                        "mismatch");
                }
                if (compare_node_id(local_node_id,
                                    envelope.origin_node_id) == 0) {
                    txn.rollback();
                    return LogicalApplyResult::success();
                }

                if (!delivery.try_mark_applied(
                        txn.handle(), envelope, bounds)) {
                    txn.rollback();
                    return LogicalApplyResult::success();
                }

                collect_logical_affected_dbis(
                    changes, affected_dbi_names);

                result = validate_logical_schema_markers(
                    txn.handle(), changes);
                if (result.ok) {
                    Connection::SyncCaptureSuppressionScope suppress_capture(
                        *m_conn, txn.handle());
                    Connection::LogicalDbiApplySuppressionScope
                        suppress_logical_capture(*m_conn, txn.handle());
                    result = m_logical_registry.preflight_then_apply(
                        txn.handle(), changes, false);
                }
                if (!result.ok) {
                    txn.rollback();
                    return result;
                }

                txn.commit();
                if (!changes.empty()) {
                    try {
                        notification =
                            m_conn->mark_sync_apply_committed(
                                1u, changes.size(), affected_dbi_names);
                        notify = true;
                    } catch (...) {
                        return result;
                    }
                }
            }
            if (notify) {
                m_conn->notify_sync_apply_observers(notification);
            }
            return result;
        }

        /// \brief Returns logical delivery features implemented by this engine.
        /// \return Local ordered-delivery and cumulative-ACK flags, not negotiated features.
        LogicalDeliveryCapabilities logical_delivery_capabilities() const {
            LogicalDeliveryCapabilities out;
            out.flags = static_cast<std::uint64_t>(
                LogicalDeliveryCapability::OrderedDelivery) |
                static_cast<std::uint64_t>(
                    LogicalDeliveryCapability::CumulativeAcknowledgement);
            return out;
        }

        /// \brief Builds this engine's capability hello after local init.
        /// \return Local node, database and supported features; no peer has been verified.
        /// \throws std::logic_error If either local identifier is zero.
        LogicalDeliveryHello logical_delivery_hello() const {
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            MetaStore meta(m_conn->env_handle());
            meta.open(txn.handle());
            LogicalDeliveryHello out;
            out.node_id = meta.get_node_id(txn.handle());
            out.db_uuid = meta.get_db_uuid(txn.handle());
            if (is_zero_sync_id(out.node_id) || is_zero_sync_id(out.db_uuid)) {
                throw std::logic_error(
                    "SyncEngine local identity is not initialised");
            }
            out.capabilities = logical_delivery_capabilities();
            return out;
        }

        /// \brief Applies one strictly ordered logical delivery envelope.
        /// \details This is distinct from the legacy unordered delivery API.
        /// It accepts only the next contiguous origin sequence, acknowledges
        /// persisted exact duplicate and self-origin no-ops through their own
        /// sequence, and reports a gap as a retryable acknowledgement without invoking
        /// logical adapters. Exact duplicate validation does not require a
        /// currently registered adapter or schema marker.
        /// \param envelope Ordered delivery for this database.
        /// \param bounds Optional borrowed codec limits.
        /// \return ACK through this sequence on success, or failure with at most an
        /// earlier prefix. A replay without its exact persisted marker fails.
        LogicalDeliveryAcknowledgement apply_ordered_logical_delivery_envelope(
                const LogicalDeliveryEnvelope& envelope,
                const CodecBounds* bounds = nullptr) {
            return apply_ordered_logical_delivery_envelope(
                envelope,
                static_cast<const LogicalDeliveryCapabilities*>(nullptr),
                bounds);
        }

        /// \brief Applies one ordered delivery with sender feature context.
        /// \details The envelope-only overload preserves the earlier public
        /// contract and therefore uses conservative acknowledgements.
        /// An exact duplicate can acknowledge the stored contiguous frontier when
        /// the sender supports cumulative ACKs. A self-origin no-op acknowledges
        /// only its own sequence. A failed replay confirms no prefix.
        /// \param envelope Ordered delivery for this database.
        /// \param sender_capabilities Borrowed sender features, or null for conservative ACKs.
        /// \param bounds Optional borrowed codec limits.
        /// \param receiver Optional expected local node id, checked before applying.
        /// \return ACK for a new commit or accepted no-op; failure may report earlier progress.
        /// \throws MdbxException If the write transaction cannot commit.
        LogicalDeliveryAcknowledgement apply_ordered_logical_delivery_envelope(
                const LogicalDeliveryEnvelope& envelope,
                const LogicalDeliveryCapabilities* sender_capabilities,
                const CodecBounds* bounds = nullptr,
                const NodeId* receiver = nullptr) {
            LogicalDeliveryAcknowledgement acknowledgement;
            acknowledgement.destination_db_uuid = envelope.destination_db_uuid;
            acknowledgement.origin_node_id = envelope.origin_node_id;
            try {
                validate_logical_delivery_envelope(envelope, bounds);
            } catch (const std::exception& e) {
                set_logical_delivery_acknowledgement_failure(
                    acknowledgement, e.what(), false, bounds);
                return acknowledgement;
            } catch (...) {
                set_logical_delivery_acknowledgement_failure(
                    acknowledgement,
                    "Logical ordered delivery envelope validation failed",
                    false, bounds);
                return acknowledgement;
            }

            const std::vector<LogicalChange>& changes = envelope.frame.changes;
            std::vector<std::string> affected_dbi_names;
            Connection::SyncApplyNotification notification;
            bool notify = false;
            {
                const Connection::SyncApplyWriteGuard sync_apply_guard =
                    m_conn->sync_apply_write_guard();
                auto txn = m_conn->transaction(TransactionMode::WRITABLE);
                MetaStore meta(m_conn->env_handle());
                LogicalDeliveryStore delivery(m_conn->env_handle());
                LogicalDeliveryOrderStore order(m_conn->env_handle());
                meta.open(txn.handle());
                delivery.open(txn.handle());
                order.open(txn.handle());

                const DbId local_db_uuid = meta.get_db_uuid(txn.handle());
                const NodeId local_node_id = meta.get_node_id(txn.handle());
                acknowledgement.destination_db_uuid = local_db_uuid;
                acknowledgement.receiver_node_id = local_node_id;
                if (compare_node_id(local_db_uuid,
                                    envelope.destination_db_uuid) != 0) {
                    set_logical_delivery_acknowledgement_failure(
                        acknowledgement,
                        "Logical ordered delivery destination db_uuid mismatch",
                        false, bounds);
                    txn.rollback();
                    return acknowledgement;
                }
                if (receiver != nullptr &&
                    compare_node_id(local_node_id, *receiver) != 0) {
                    set_logical_delivery_acknowledgement_failure(
                        acknowledgement,
                        "Logical ordered delivery receiver node_id mismatch",
                        false, bounds);
                    txn.rollback();
                    return acknowledgement;
                }
                if (compare_node_id(local_node_id,
                                    envelope.origin_node_id) == 0) {
                    acknowledgement.acknowledged_through =
                        envelope.origin_sequence;
                    txn.rollback();
                    return acknowledgement;
                }

                const std::uint64_t last = order.last_applied(
                    txn.handle(), envelope.origin_node_id);
                // A failed replay cannot confirm the sender's history. Until
                // its exact marker matches, leave the failure frontier at zero.
                if (envelope.origin_sequence <= last) {
                    bool exact_replay = false;
                    try {
                        exact_replay = delivery.contains(
                            txn.handle(), envelope, bounds);
                    } catch (const std::exception& e) {
                        set_logical_delivery_acknowledgement_failure(
                            acknowledgement, e.what(), false, bounds);
                        txn.rollback();
                        return acknowledgement;
                    } catch (...) {
                        set_logical_delivery_acknowledgement_failure(
                            acknowledgement,
                            "Logical ordered delivery replay validation failed",
                            false, bounds);
                        txn.rollback();
                        return acknowledgement;
                    }
                    if (!exact_replay) {
                        set_logical_delivery_acknowledgement_failure(
                            acknowledgement,
                            "Logical ordered delivery replay identity is missing or conflicts",
                            false, bounds);
                        txn.rollback();
                        return acknowledgement;
                    }
                    if (sender_capabilities != nullptr &&
                        sender_capabilities->supports(
                            LogicalDeliveryCapability::CumulativeAcknowledgement)) {
                        acknowledgement.acknowledged_through = last;
                    } else {
                        acknowledgement.acknowledged_through =
                            envelope.origin_sequence;
                    }
                    txn.rollback();
                    return acknowledgement;
                }
                acknowledgement.acknowledged_through = last;
                if (last == (std::numeric_limits<std::uint64_t>::max)() ||
                    envelope.origin_sequence != last + 1u) {
                    set_logical_delivery_acknowledgement_failure(
                        acknowledgement,
                        "Logical ordered delivery sequence gap", true, bounds);
                    txn.rollback();
                    return acknowledgement;
                }

                const LogicalApplyResult origin_validation =
                    validate_ordered_logical_schema_origins(
                        txn.handle(), changes, envelope.origin_node_id);
                if (!origin_validation.ok) {
                    set_logical_delivery_acknowledgement_failure(
                        acknowledgement, origin_validation.error,
                        origin_validation.retryable, bounds);
                    txn.rollback();
                    return acknowledgement;
                }
                if (!delivery.try_mark_applied(txn.handle(), envelope, bounds)) {
                    set_logical_delivery_acknowledgement_failure(
                        acknowledgement,
                        "Logical ordered delivery marker conflicts with order state",
                        false, bounds);
                    txn.rollback();
                    return acknowledgement;
                }

                collect_logical_affected_dbis(changes, affected_dbi_names);
                const LogicalApplyResult validation =
                    validate_logical_schema_markers(txn.handle(), changes);
                if (!validation.ok) {
                    set_logical_delivery_acknowledgement_failure(
                        acknowledgement, validation.error,
                        validation.retryable, bounds);
                    txn.rollback();
                    return acknowledgement;
                }
                LogicalApplyResult apply_result;
                {
                    Connection::SyncCaptureSuppressionScope suppress_capture(
                        *m_conn, txn.handle());
                    Connection::LogicalDbiApplySuppressionScope
                        suppress_logical_capture(*m_conn, txn.handle());
                    apply_result = m_logical_registry.preflight_then_apply(
                        txn.handle(), changes, true);
                }
                if (!apply_result.ok) {
                    set_logical_delivery_acknowledgement_failure(
                        acknowledgement, apply_result.error,
                        apply_result.retryable, bounds);
                    txn.rollback();
                    return acknowledgement;
                }
                order.advance(txn.handle(), envelope.origin_node_id,
                              envelope.origin_sequence);
                txn.commit();
                acknowledgement.acknowledged_through =
                    envelope.origin_sequence;
                if (!changes.empty()) {
                    try {
                        notification = m_conn->mark_sync_apply_committed(
                            1u, changes.size(), affected_dbi_names);
                        notify = true;
                    } catch (...) {
                        return acknowledgement;
                    }
                }
            }
            if (notify) {
                m_conn->notify_sync_apply_observers(notification);
            }
            return acknowledgement;
        }

        /// \brief Applies a receiver-bound ordered delivery request.
        /// \param request Envelope, expected receiver and sender features.
        /// \param bounds Optional borrowed codec limits.
        /// \return Ordered ACK; a receiver mismatch fails before applying the frame.
        LogicalDeliveryAcknowledgement apply_ordered_logical_delivery_request(
                const LogicalDeliveryRequest& request,
                const CodecBounds* bounds = nullptr) {
            return apply_ordered_logical_delivery_envelope(
                request.envelope, &request.sender_capabilities, bounds,
                &request.receiver_node_id);
        }

        /// \brief Decodes and applies a logical delivery envelope.
        /// \param encoded Borrowed unordered delivery envelope bytes.
        /// \param bounds Optional borrowed codec limits.
        /// \return Unordered apply result, including decode and apply exceptions as failures.
        LogicalApplyResult apply_logical_delivery_envelope_bytes(
                const std::vector<std::uint8_t>& encoded,
                const CodecBounds* bounds = nullptr) {
            LogicalDeliveryEnvelope envelope;
            try {
                envelope =
                    LogicalDeliveryEnvelopeCodec::decode(encoded, bounds);
            } catch (const std::exception& e) {
                return LogicalApplyResult::failure(
                    std::string(
                        "Logical delivery envelope decode failed: ") +
                    e.what());
            } catch (...) {
                return LogicalApplyResult::failure(
                    "Logical delivery envelope decode failed");
            }

            try {
                return apply_logical_delivery_envelope(envelope, bounds);
            } catch (const std::exception& e) {
                return LogicalApplyResult::failure(
                    std::string(
                        "Logical delivery envelope apply failed: ") +
                    e.what());
            } catch (...) {
                return LogicalApplyResult::failure(
                    "Logical delivery envelope apply failed");
            }
        }

        /// \brief Prunes acknowledged logical delivery replay markers.
        /// \details Persists a per-origin watermark and removes markers whose
        /// sequence is at or below \p safe_through_sequence in one write
        /// transaction. The caller must supply this boundary only after its
        /// delivery/acknowledgement protocol guarantees that no unseen
        /// envelope at or below it can arrive later. Future replay at or below
        /// the persisted watermark is a successful stale no-op.
        /// \param origin Unordered delivery origin, not a receiver id.
        /// \param safe_through_sequence Inclusive caller-certified safe prefix.
        /// \return Number of removed replay markers.
        std::size_t prune_logical_delivery_markers(
                const NodeId& origin,
                std::uint64_t safe_through_sequence) {
            const Connection::SyncApplyWriteGuard sync_apply_guard =
                m_conn->sync_apply_write_guard();
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            initialize_system_stores(txn.handle());
            LogicalDeliveryStore delivery(m_conn->env_handle());
            const std::size_t removed = delivery.prune_up_to(
                txn.handle(), origin, safe_through_sequence);
            txn.commit();
            return removed;
        }

        /// \brief Persists a locally-originated ordered logical delivery.
        /// \details Sequences are allocated per destination database and
        /// origin; receiver routes retain their own pending state.
        /// This only enqueues the envelope; transport dispatch and receiver
        /// acknowledgements are separate protocol layers.
        /// \param destination Target logical database.
        /// \param receiver Node whose outbox route should retain the frame.
        /// \param frame Decoded changes to queue.
        /// \param bounds Optional borrowed codec limits.
        /// \return Committed envelope with the assigned local sequence.
        /// \throws std::logic_error If the local node is uninitialized.
        LogicalDeliveryEnvelope enqueue_logical_delivery(
                const DbId& destination,
                const NodeId& receiver,
                const LogicalChangeFrame& frame,
                const CodecBounds* bounds = nullptr) {
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            const LogicalDeliveryEnvelope envelope = enqueue_logical_delivery(
                txn.handle(), destination, receiver, frame, bounds);
            txn.commit();
            return envelope;
        }

        /// \brief Persists one delivery in a caller-owned write transaction.
        /// \details This does not commit or roll back \p txn. It is the
        /// transaction-bound outbox API used by logical capture sessions to
        /// atomically commit their table mutations and queued delivery.
        /// \param txn Borrowed active writer on this environment.
        /// \param destination Target logical database.
        /// \param receiver Node whose outbox route should retain the frame.
        /// \param frame Decoded changes to queue.
        /// \param bounds Optional borrowed codec limits.
        /// \return Assigned envelope; dispatch only after the caller commits.
        /// \throws std::invalid_argument If the transaction is null or foreign.
        /// \throws std::logic_error If the local node is uninitialized.
        LogicalDeliveryEnvelope enqueue_logical_delivery(
                MDBX_txn* txn,
                const DbId& destination,
                const NodeId& receiver,
                const LogicalChangeFrame& frame,
                const CodecBounds* bounds = nullptr) override {
            txn = checked_external_txn(
                txn, "SyncEngine::enqueue_logical_delivery");
            initialize_system_stores(txn);
            MetaStore meta(m_conn->env_handle());
            LogicalOutboxStore outbox(m_conn->env_handle());
            meta.open(txn);
            const NodeId origin = meta.get_node_id(txn);
            if (is_zero_sync_id(origin)) {
                throw std::logic_error(
                    "SyncEngine local node identity is not initialised");
            }
            return outbox.enqueue(txn, destination, receiver, origin, frame,
                                  bounds);
        }

        /// \brief Appends one receiver-neutral local logical journal frame.
        /// \details This records the change atomically without selecting a
        /// delivery peer. Use materialize_logical_journal() to create one or
        /// more receiver-specific outbox routes later.
        /// \param destination Logical database for this journal.
        /// \param frame Decoded changes to record.
        /// \param bounds Optional borrowed codec limits.
        /// \return Committed envelope with its assigned journal sequence.
        /// \throws std::logic_error For missing local identity or legacy outbox state at startup.
        LogicalDeliveryEnvelope append_logical_journal(
                const DbId& destination,
                const LogicalChangeFrame& frame,
                const CodecBounds* bounds = nullptr) {
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            const LogicalDeliveryEnvelope envelope = append_logical_journal(
                txn.handle(), destination, frame, bounds);
            txn.commit();
            return envelope;
        }

        /// \brief Appends one receiver-neutral frame in a caller-owned transaction.
        /// \details This does not commit or roll back \p txn, so callers can
        /// atomically persist their table mutation and its logical journal frame.
        /// \param txn Borrowed active writer on this environment.
        /// \param destination Logical database for this journal.
        /// \param frame Decoded changes to record.
        /// \param bounds Optional borrowed codec limits.
        /// \return Assigned envelope; the sequence is provisional until commit.
        /// \throws std::invalid_argument If the transaction is null or foreign.
        /// \throws std::logic_error For missing local identity or legacy outbox state at startup.
        LogicalDeliveryEnvelope append_logical_journal(
                MDBX_txn* txn,
                const DbId& destination,
                const LogicalChangeFrame& frame,
                const CodecBounds* bounds = nullptr) {
            txn = checked_external_txn(txn, "SyncEngine::append_logical_journal");
            initialize_system_stores(txn);
            MetaStore meta(m_conn->env_handle());
            LogicalJournalStore journal(m_conn->env_handle());
            LogicalOutboxStore outbox(m_conn->env_handle());
            meta.open(txn);
            const NodeId origin = meta.get_node_id(txn);
            if (is_zero_sync_id(origin)) {
                throw std::logic_error(
                    "SyncEngine local node identity is not initialised");
            }
            if (!journal.is_initialized(txn)) {
                if (outbox.has_persistent_state(txn)) {
                    throw std::logic_error(
                        "logical journal cannot start with legacy outbox state");
                }
                journal.initialize(txn);
            }
            return journal.append(txn, destination, origin, frame, bounds);
        }

        /// \brief Projects pending local journal frames onto one receiver route.
        /// \param destination Logical database represented by the local journal.
        /// \param receiver Receiver node selected by routing configuration.
        /// \param limit Maximum number of frames to project, or zero for all.
        /// \param bounds Optional additional validation bounds.
        /// \return Number of newly projected receiver-specific outbox entries.
        /// \throws std::logic_error For missing local identity or a route owned by another origin.
        std::size_t materialize_logical_journal(
                const DbId& destination,
                const NodeId& receiver,
                std::size_t limit = 0u,
                const CodecBounds* bounds = nullptr) {
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            const std::size_t projected = materialize_logical_journal(
                txn.handle(), destination, receiver, limit, bounds);
            txn.commit();
            return projected;
        }

        /// \brief Projects local journal frames in a caller-owned transaction.
        /// \details Projection is contiguous and idempotent for a route whose
        /// origin is the local node. It does not commit or roll back \p txn.
        /// \param txn Borrowed active writer on this environment.
        /// \param destination Logical database for this journal.
        /// \param receiver Node whose route should receive the projected frames.
        /// \param limit Maximum frames, or zero for all remaining frames.
        /// \param bounds Optional borrowed codec limits.
        /// \return Newly projected outbox entry count, provisional until commit.
        /// \throws std::invalid_argument If the transaction is null or foreign.
        /// \throws std::logic_error For missing local identity or a route owned by another origin.
        std::size_t materialize_logical_journal(
                MDBX_txn* txn,
                const DbId& destination,
                const NodeId& receiver,
                std::size_t limit = 0u,
                const CodecBounds* bounds = nullptr) {
            txn = checked_external_txn(
                txn, "SyncEngine::materialize_logical_journal");
            initialize_system_stores(txn);
            MetaStore meta(m_conn->env_handle());
            LogicalJournalStore journal(m_conn->env_handle());
            LogicalOutboxStore outbox(m_conn->env_handle());
            meta.open(txn);
            const NodeId origin = meta.get_node_id(txn);
            if (is_zero_sync_id(origin)) {
                throw std::logic_error(
                    "SyncEngine local node identity is not initialised");
            }
            const NodeId route_origin = outbox.route_origin(
                txn, destination, receiver);
            if (!is_zero_sync_id(route_origin) &&
                compare_node_id(route_origin, origin) != 0) {
                throw std::logic_error(
                    "logical journal route belongs to a different origin");
            }
            const std::uint64_t projected_through = outbox.known_tail(
                txn, destination, receiver);
            std::size_t projected = 0u;
            journal.for_each_after(txn, destination, origin, projected_through,
                [&outbox, txn, &receiver, bounds, &projected](
                        const LogicalDeliveryEnvelope& envelope) {
                    outbox.project(txn, receiver, envelope, bounds);
                    ++projected;
                }, bounds, limit);
            return projected;
        }

        /// \brief Returns the highest local logical journal sequence.
        /// \param destination Logical database for this journal.
        /// \return Last sequence for the local origin, or zero if none.
        /// \throws std::logic_error If the local node is uninitialized.
        std::uint64_t logical_journal_known_tail(
                const DbId& destination) const {
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            MetaStore meta(m_conn->env_handle());
            LogicalJournalStore journal(m_conn->env_handle());
            meta.open(txn.handle());
            const NodeId origin = meta.get_node_id(txn.handle());
            if (is_zero_sync_id(origin)) {
                throw std::logic_error(
                    "SyncEngine local node identity is not initialised");
            }
            return journal.known_tail(txn.handle(), destination, origin);
        }

        /// \brief Lists locally queued ordered deliveries for one receiver.
        /// \param destination Target logical database.
        /// \param receiver Node whose queue to inspect.
        /// \param limit Maximum envelopes, or zero for all pending entries.
        /// \param bounds Optional borrowed codec limits.
        /// \return Owned envelopes in sequence order. Reading does not acknowledge them.
        std::vector<LogicalDeliveryEnvelope> pending_logical_deliveries(
                const DbId& destination,
                const NodeId& receiver,
                std::size_t limit = 0u,
                const CodecBounds* bounds = nullptr) const {
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            LogicalOutboxStore outbox(m_conn->env_handle());
            return outbox.list_pending(txn.handle(), destination, receiver,
                                       limit, bounds);
        }

        /// \brief Returns whether any receiver route has pending delivery.
        /// \details A raw-only worker uses this before it can obtain a
        /// receiver-specific logical hello.
        /// \param destination Target logical database.
        /// \param bounds Optional borrowed codec limits.
        /// \return True for pending outbox work; unprojected journal frames do not count.
        bool has_pending_logical_deliveries(
                const DbId& destination,
                const CodecBounds* bounds = nullptr) const {
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            LogicalOutboxStore outbox(m_conn->env_handle());
            return outbox.has_pending_for_destination(txn.handle(), destination,
                                                      bounds);
        }

        /// \brief Persists a cumulative acknowledgement and removes its prefix.
        /// \details The caller must validate the peer and ACK first. This operation
        /// checks the local route and sequence, not remote durability or common history.
        /// \param destination Target logical database.
        /// \param receiver Node that acknowledged this route.
        /// \param acknowledged_through Inclusive confirmed sequence.
        /// \return Entries removed, or zero for the current frontier.
        /// \throws std::invalid_argument For an unknown route, regression or ACK beyond the tail.
        /// \throws std::runtime_error If the new ACK target is missing or inconsistent.
        std::size_t acknowledge_logical_deliveries(
                const DbId& destination,
                const NodeId& receiver,
                std::uint64_t acknowledged_through) {
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            initialize_system_stores(txn.handle());
            LogicalOutboxStore outbox(m_conn->env_handle());
            const std::size_t removed = outbox.acknowledge_through(
                txn.handle(), destination, receiver, acknowledged_through);
            txn.commit();
            return removed;
        }

        /// \brief Returns the persisted cumulative acknowledgement frontier.
        /// \param destination Target logical database.
        /// \param receiver Node whose route to inspect.
        /// \return Last ACK stored by the sender, or zero if none in the outbox.
        std::uint64_t logical_delivery_acknowledged_through(
                const DbId& destination,
                const NodeId& receiver) const {
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            LogicalOutboxStore outbox(m_conn->env_handle());
            return outbox.acknowledged_through(txn.handle(), destination,
                                               receiver);
        }

        /// \brief Returns the highest locally persisted delivery sequence.
        /// \details This durable value bounds any cumulative acknowledgement
        /// accepted from a peer, including after a sender restart.
        /// \param destination Target logical database.
        /// \param receiver Node whose route to inspect.
        /// \return Last sequence queued for this route, including acknowledged entries,
        /// or zero if the route is absent from the outbox.
        std::uint64_t logical_delivery_known_tail(
                const DbId& destination,
                const NodeId& receiver) const {
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            LogicalOutboxStore outbox(m_conn->env_handle());
            return outbox.known_tail(txn.handle(), destination, receiver);
        }

        /// \brief Delivers a pending ordered outbox prefix to one capable peer.
        /// \details A negotiated cumulative acknowledgement can advance through
        /// the sender's persisted known tail, including after restart. A failed
        /// acknowledgement can advance only an earlier prefix; it can never
        /// acknowledge the delivery that failed.
        /// Existing raw sync peers do not implement \c ILogicalDeliveryPeer and
        /// therefore cannot be passed to this opt-in API.
        /// Progress commits per accepted ACK. On error or cancellation read the
        /// persisted frontier before retrying; earlier deliveries may have succeeded.
        /// \param peer Borrowed ordered-delivery endpoint, used only during this call.
        /// \param destination Expected database id in the peer hello.
        /// \param receiver Expected peer node id and local route key.
        /// \param limit Maximum pending entries to select, or zero for all.
        /// \param bounds Optional borrowed codec limits.
        /// \param cancel_token Optional borrowed cooperative cancellation signal.
        /// \return Dispatch result for the selected prefix, not a replica readiness check.
        LogicalDeliveryDispatchResult deliver_pending_logical_deliveries(
                ILogicalDeliveryPeer& peer,
                const DbId& destination,
                const NodeId& receiver,
                std::size_t limit = 0u,
                const CodecBounds* bounds = nullptr,
                const CancellationToken* cancel_token = nullptr) {
            try {
                if (cancel_token != nullptr &&
                    cancel_token->is_cancellation_requested()) {
                    return LogicalDeliveryDispatchResult::failure(
                        "Logical delivery dispatch cancelled", true);
                }
                const LogicalDeliveryHello local = logical_delivery_hello();
                const LogicalDeliveryHello remote =
                    peer.logical_delivery_hello_with_cancel(cancel_token);
                if (compare_node_id(remote.db_uuid, destination) != 0) {
                    return LogicalDeliveryDispatchResult::failure(
                        "Logical delivery peer destination db_uuid mismatch");
                }
                if (compare_node_id(remote.node_id, receiver) != 0) {
                    return LogicalDeliveryDispatchResult::failure(
                        "Logical delivery peer receiver node_id mismatch");
                }
                if (!logical_delivery_capability_negotiated(
                        local.capabilities, remote.capabilities,
                        LogicalDeliveryCapability::OrderedDelivery)) {
                    return LogicalDeliveryDispatchResult::failure(
                        "Logical delivery peer does not support OrderedDelivery");
                }
                const bool cumulative_acknowledgement_negotiated =
                    logical_delivery_capability_negotiated(
                        local.capabilities, remote.capabilities,
                        LogicalDeliveryCapability::CumulativeAcknowledgement);

                LogicalDeliveryDispatchResult out;
                const std::vector<LogicalDeliveryEnvelope> pending =
                    pending_logical_deliveries(destination, receiver, limit,
                                               bounds);
                out.acknowledged_through =
                    logical_delivery_acknowledged_through(destination, receiver);
                const std::uint64_t known_tail =
                    logical_delivery_known_tail(destination, receiver);
                for (std::size_t i = 0; i < pending.size(); ++i) {
                    if (cancel_token != nullptr &&
                        cancel_token->is_cancellation_requested()) {
                        return LogicalDeliveryDispatchResult::failure(
                            "Logical delivery dispatch cancelled", true);
                    }
                    if (pending[i].origin_sequence <=
                        out.acknowledged_through) {
                        continue;
                    }
                    LogicalDeliveryRequest request;
                    request.receiver_node_id = receiver;
                    request.envelope = pending[i];
                    request.sender_capabilities = local.capabilities;
                    const LogicalDeliveryAcknowledgement acknowledgement =
                        peer.deliver_ordered_logical_request_with_cancel(
                            request, bounds, cancel_token);
                    try {
                        validate_logical_delivery_acknowledgement_for_sender(
                            acknowledgement, pending[i], receiver, known_tail,
                            cumulative_acknowledgement_negotiated, bounds);
                    } catch (const std::exception& e) {
                        return LogicalDeliveryDispatchResult::failure(
                            e.what());
                    }
                    if (acknowledgement.acknowledged_through >
                        out.acknowledged_through) {
                        acknowledge_logical_deliveries(
                            destination,
                            receiver,
                            acknowledgement.acknowledged_through);
                        out.acknowledged_through =
                            acknowledgement.acknowledged_through;
                    }
                    if (!acknowledgement.ok) {
                        out.ok = false;
                        out.retryable = acknowledgement.retryable;
                        out.error = acknowledgement.error;
                        return out;
                    }
                    ++out.delivered;
                }
                return out;
            } catch (const std::exception& e) {
                return LogicalDeliveryDispatchResult::failure(e.what(), true);
            } catch (...) {
                return LogicalDeliveryDispatchResult::failure(
                    "Logical delivery dispatch failed", true);
            }
        }

        /// \brief Prunes ordered-delivery replay markers through its frontier.
        /// \details This is safe only after the sender can no longer retry the
        /// pruned prefix. Ordered duplicate delivery requires the exact persisted
        /// marker to validate replay identity; a replay below the frontier whose
        /// marker was pruned is rejected fail-closed. Do not mix unordered
        /// envelopes from the same origin with this pruning lifecycle.
        /// \param origin Ordered delivery origin whose replay evidence may be retired.
        /// \return Number of markers removed through the local contiguous frontier.
        std::size_t prune_ordered_logical_delivery_markers(
                const NodeId& origin) {
            const Connection::SyncApplyWriteGuard sync_apply_guard =
                m_conn->sync_apply_write_guard();
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            initialize_system_stores(txn.handle());
            LogicalDeliveryOrderStore order(m_conn->env_handle());
            LogicalDeliveryStore delivery(m_conn->env_handle());
            const std::uint64_t frontier =
                order.last_applied(txn.handle(), origin);
            if (frontier == 0u) {
                txn.rollback();
                return 0u;
            }
            const std::size_t removed = delivery.prune_up_to(
                txn.handle(), origin, frontier);
            txn.commit();
            return removed;
        }

        /// \brief Applies a single \c ChangeBatch to local DBIs inside \p txn.
        /// \details The caller commits a successful transaction. User DBIs
        /// are opened lazily by name with the captured \c ChangeOp::dbi_flags plus
        /// \c MDBX_CREATE so destination tables keep compatible MDBX flags.
        /// Roll back on conflict or exception. This low-level form does not validate
        /// a peer or send post-commit notifications.
        /// \param txn Borrowed active writer on this environment.
        /// \param batch One raw batch for the intended database.
        /// \return Applied pending commit, skipped replay or self-origin, or conflict.
        /// \throws std::invalid_argument If the transaction is null or foreign.
        ApplyResult apply_batch(MDBX_txn* txn, const ChangeBatch& batch) {
            return apply_batch_ex(txn, batch).result;
        }

        /// \brief Applies a batch and returns detailed conflict diagnostics.
        /// \details This is the diagnostic form of \c apply_batch(). It keeps
        /// the same write semantics while exposing whether a conflict was a
        /// sequence gap, an inconsistent batch schema, or a destination DBI
        /// flag mismatch. Roll back on conflict. PhysicalKeyMismatch may
        /// follow partial work and marks the caller's writer abort-only.
        /// \param txn Borrowed active writer on this environment.
        /// \param batch One raw batch for the intended database.
        /// \return Outcome and diagnostics; success does not commit the writer.
        /// \throws std::invalid_argument If the transaction is null or foreign.
        ApplyOutcome apply_batch_ex(MDBX_txn* txn, const ChangeBatch& batch) {
            txn = checked_external_txn(txn, "SyncEngine::apply_batch_ex");
            ApplyOutcome outcome = make_apply_outcome(ApplyResult::Applied, batch, 0);
            MetaStore meta(m_conn->env_handle());
            AppliedStore applied(m_conn->env_handle());
            meta.open(txn);
            applied.open(txn);

            const NodeId local_node = meta.get_node_id(txn);
            if (compare_node_id(batch.origin_node_id, local_node) == 0) {
                outcome.result = ApplyResult::Skipped;
                return outcome;
            }

            const std::uint64_t last = applied.last_applied_seq(txn, batch.origin_node_id);
            outcome.last_applied_seq = last;
            if (batch.seq <= last) {
                outcome.result = ApplyResult::Skipped;
                return outcome;
            }
            if (batch.seq != last + 1) {
                outcome.result = ApplyResult::Conflict;
                outcome.conflict_reason = ApplyConflictReason::SequenceGap;
                return outcome;
            }
            VersionedDbiStore versioned_dbis(m_conn->env_handle());
            std::vector<bool> versioned_ops;
            if (!validate_versioned_dbi_batch(
                    txn, batch, versioned_dbis, versioned_ops, &outcome)) {
                return outcome;
            }
            std::vector<BatchDbiFlags> batch_dbis;
            if (!collect_batch_dbi_flags(batch, batch_dbis, &outcome)) return outcome;

            ApplyCache dbi_cache;
            if (!preflight_batch_user_dbis(txn, batch_dbis, dbi_cache, &outcome)) {
                return outcome;
            }
            const DbId local_db_id = meta.get_db_uuid(txn);
            if (!is_zero_sync_id(local_db_id)) {
                ReceiverReplicationModeStore receiver_mode(
                    m_conn->env_handle());
                receiver_mode.open(txn);
                if (!receiver_mode.claim_full_global(txn, local_db_id)) {
                    outcome.result = ApplyResult::Conflict;
                    outcome.conflict_reason =
                        ApplyConflictReason::ReceiverModeConflict;
                    return outcome;
                }
            }
            IdentityIndexStore identity_index(m_conn->env_handle());
            if (std::find(versioned_ops.begin(), versioned_ops.end(), true) !=
                versioned_ops.end()) {
                identity_index.open(txn);
            }
            for (std::size_t i = 0u; i < batch.ops.size(); ++i) {
                const ChangeOp& op = batch.ops[i];
                const bool ok = versioned_ops[i]
                    ? apply_lww_one_op(txn, op, batch.origin_node_id, batch.seq, dbi_cache, identity_index)
                    : apply_one_op(txn, op, dbi_cache);
                if (!ok) {
                    // This conflict can depend on earlier operations in the
                    // very same batch. A caller-owned writer must not commit.
                    check_mdbx(mdbx_txn_break(txn), "Reject incompatible raw key");
                    outcome.result = ApplyResult::Conflict;
                    outcome.conflict_reason = ApplyConflictReason::PhysicalKeyMismatch;
                    outcome.dbi_name = op.dbi_name;
                    return outcome;
                }
            }
            applied.set_last_applied_seq(txn, batch.origin_node_id, batch.seq);
            outcome.result = ApplyResult::Applied;
            outcome.conflict_reason = ApplyConflictReason::None;
            outcome.last_applied_seq = batch.seq;
            return outcome;
        }

        /// \brief Returns a stable short name for an apply conflict reason.
        /// \param reason Diagnostic from a raw apply outcome.
        /// \return Static string literal, or "unknown" for an unrecognized reason.
        static const char* apply_conflict_reason_name(ApplyConflictReason reason) {
            switch (reason) {
                case ApplyConflictReason::None:
                    return "none";
                case ApplyConflictReason::SequenceGap:
                    return "sequence_gap";
                case ApplyConflictReason::InconsistentBatchDbiFlags:
                    return "inconsistent_batch_dbi_flags";
                case ApplyConflictReason::ExistingDbiFlagsMismatch:
                    return "existing_dbi_flags_mismatch";
                case ApplyConflictReason::ReservedDbiName:
                    return "reserved_dbi_name";
                case ApplyConflictReason::MissingLwwRevision:
                    return "missing_lww_revision";
                case ApplyConflictReason::UnsupportedLwwOperation:
                    return "unsupported_lww_operation";
                case ApplyConflictReason::LwwPolicyDisabled:
                    return "lww_policy_disabled";
                case ApplyConflictReason::UnexpectedLwwRevision:
                    return "unexpected_lww_revision";
                case ApplyConflictReason::ReceiverModeConflict:
                    return "receiver_mode_conflict";
                case ApplyConflictReason::PhysicalKeyMismatch:
                    return "physical_key_mismatch";
            }
            return "unknown";
        }

        /// \brief Advertises the separate selective-replication v1 protocol.
        /// \return Local identities and supported features, not a scope registration.
        SelectiveReplicationHello selective_replication_hello() const {
            SelectiveReplicationHello hello;
            hello.node_id = local_node_id();
            hello.db_id = db_uuid();
            hello.capabilities.flags =
                selective_replication_supported_capability_flags();
            return hello;
        }

        /// \brief Reads one durable scope-local receiver cursor.
        /// \details Absence of optional selective state returns zero without
        /// creating a named DBI.
        /// \param scope_id Registered selective scope identifier.
        /// \return Last sequence for the scope, or zero when absent.
        /// \throws std::invalid_argument For an empty scope id.
        std::uint64_t scoped_applied_sequence(
                const std::string& scope_id) const {
            if (scope_id.empty()) {
                throw std::invalid_argument("scope_id must not be empty");
            }
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            ScopedProgressStore progress(m_conn->env_handle());
            if (!progress.open_existing(txn.handle())) return 0u;
            return progress.last_sequence(txn.handle(), scope_id);
        }

        /// \brief Serves one bounded contiguous page from designated-writer
        /// scope-local history.
        /// \param request Database, scope, receiver position and page limits.
        /// \return Owned scoped page or a protocol error. A gap cannot be repaired
        /// by treating this page as a baseline.
        ScopedPullResponse handle_scoped_pull(
                const ScopedPullRequest& request) {
            try {
                (void)SelectiveReplicationProtocolCodec::encode_pull_request(
                    request);
            } catch (const std::exception& error) {
                return scoped_pull_failure(
                    error.what(),
                    SelectiveReplicationErrorCode::ScopeDescriptorMismatch,
                    false);
            }
            if (!db_id_matches(request.db_id)) {
                return scoped_pull_failure(
                    "db_id mismatch",
                    SelectiveReplicationErrorCode::DbIdMismatch, false);
            }
            if (request.cancel_token.is_cancellation_requested()) {
                return scoped_pull_failure(
                    "scoped pull cancelled",
                    SelectiveReplicationErrorCode::Cancelled, true);
            }

            ScopedPullResponse out;
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            SelectiveReplicationStore scopes(m_conn->env_handle());
            if (!scopes.open_existing(txn.handle()) ||
                !scopes.get(txn.handle(), request.scope_id, out.descriptor)) {
                return scoped_pull_failure(
                    "selective scope is not registered",
                    SelectiveReplicationErrorCode::ScopeDescriptorMismatch,
                    false);
            }
            MetaStore meta(m_conn->env_handle());
            meta.open(txn.handle());
            if (compare_node_id(meta.get_node_id(txn.handle()),
                                out.descriptor.designated_writer_origin) != 0) {
                return scoped_pull_failure(
                    "scoped pull must target the designated writer",
                    SelectiveReplicationErrorCode::WrongDesignatedWriter,
                    false);
            }

            ScopedProgressStore progress(m_conn->env_handle());
            ScopedChangeLogStore history(m_conn->env_handle());
            const bool has_progress = progress.open_existing(txn.handle());
            const bool has_history = history.open_existing(txn.handle());
            out.remote_tail = has_progress
                ? progress.last_sequence(txn.handle(), request.scope_id)
                : 0u;
            out.remote_tail_known = true;
            if (request.have_sequence > out.remote_tail) {
                return scoped_pull_failure(
                    "receiver scoped cursor is ahead of source tail",
                    SelectiveReplicationErrorCode::ScopedSequenceGap, true);
            }
            if (request.have_sequence == out.remote_tail) {
                return scoped_pull_response_is_encodable(out)
                    ? out
                    : scoped_pull_failure(
                          "scoped response exceeds codec bounds",
                          SelectiveReplicationErrorCode::BatchTooLarge,
                          false);
            }
            if (!has_history) {
                return scoped_pull_failure(
                    "scoped history is not retained",
                    SelectiveReplicationErrorCode::ScopedSnapshotRequired,
                    false);
            }

            std::size_t response_wire_bytes = 0u;
            try {
                response_wire_bytes =
                    SelectiveReplicationProtocolCodec::encode_pull_response(
                        out).size();
            } catch (const std::length_error&) {
                return scoped_pull_failure(
                    "scoped response descriptor exceeds codec bounds",
                    SelectiveReplicationErrorCode::BatchTooLarge, false);
            }
            const std::size_t max_response_wire_bytes =
                CodecBounds().max_transport_message_bytes;
            std::uint64_t total_bytes = 0u;
            for (std::uint64_t sequence = request.have_sequence + 1u;
                 sequence <= out.remote_tail; ++sequence) {
                if (request.cancel_token.is_cancellation_requested()) {
                    return scoped_pull_failure(
                        "scoped pull cancelled",
                        SelectiveReplicationErrorCode::Cancelled, true);
                }
                if (out.batches.size() >= request.max_batches) {
                    out.has_more = true;
                    break;
                }
                std::vector<std::uint8_t> bytes;
                if (!history.get(txn.handle(), request.scope_id,
                                 sequence, bytes)) {
                    return scoped_pull_failure(
                        "required scoped history was pruned",
                        SelectiveReplicationErrorCode::ScopedSnapshotRequired,
                        false);
                }
                if (bytes.size() > request.max_single_batch_bytes) {
                    return scoped_pull_failure(
                        "scoped batch exceeds hard size limit",
                        SelectiveReplicationErrorCode::BatchTooLarge,
                        false);
                }
                if (!out.batches.empty() &&
                    (total_bytes >= request.max_bytes ||
                     bytes.size() > request.max_bytes - total_bytes)) {
                    out.has_more = true;
                    break;
                }
                const ChangeBatch raw = ChangeBatchCodec::decode_exact(bytes);
                ScopedChangeBatch scoped = make_scoped_change_batch(
                    request.scope_id, raw);
                SelectiveReplicationErrorCode validation_error =
                    SelectiveReplicationErrorCode::None;
                std::string validation_message;
                if (!validate_scoped_batch_for_descriptor(
                        scoped, out.descriptor, validation_error,
                        validation_message)) {
                    return scoped_pull_failure(
                        validation_message, validation_error, false);
                }
                const std::size_t batch_wire_overhead =
                    8u + scoped.scope_id.size();
                if (response_wire_bytes > max_response_wire_bytes ||
                    batch_wire_overhead >
                        max_response_wire_bytes - response_wire_bytes ||
                    bytes.size() > max_response_wire_bytes -
                        response_wire_bytes - batch_wire_overhead) {
                    if (out.batches.empty()) {
                        return scoped_pull_failure(
                            "next scoped batch cannot fit the v1 response envelope",
                            SelectiveReplicationErrorCode::BatchTooLarge,
                            false);
                    }
                    out.has_more = true;
                    break;
                }
                out.batches.push_back(scoped);
                response_wire_bytes += batch_wire_overhead + bytes.size();
                total_bytes += static_cast<std::uint64_t>(bytes.size());
                if (sequence == std::numeric_limits<std::uint64_t>::max()) {
                    break;
                }
            }
            if (!out.batches.empty() &&
                out.batches.back().scope_sequence < out.remote_tail) {
                out.has_more = true;
            }
            if (!scoped_pull_response_is_encodable(out)) {
                return scoped_pull_failure(
                    "scoped response cannot fit the v1 response envelope",
                    SelectiveReplicationErrorCode::BatchTooLarge, false);
            }
            return out;
        }

        /// \brief Atomically applies descriptor-bound scoped history.
        /// \details Receiver mode, descriptor admission, user mutations,
        /// retained duplicate evidence, and scoped progress commit together.
        /// The global `_mdbxc_applied` cursor is never changed.
        /// \param request Scope descriptor, designated sender and ordered scoped batches.
        /// \return Committed scope position on success or a protocol error.
        ScopedPushResponse handle_scoped_push(
                const ScopedPushRequest& request) {
            ScopedPushResponse out;
            out.scope_id = request.descriptor.scope_id;
            if (!db_id_matches(request.db_id)) {
                return scoped_push_failure(
                    out.scope_id, 0u, "db_id mismatch",
                    SelectiveReplicationErrorCode::DbIdMismatch, false);
            }
            if (compare_node_id(request.sender,
                                request.descriptor.designated_writer_origin) != 0) {
                return scoped_push_failure(
                    out.scope_id, scoped_applied_sequence(out.scope_id),
                    "scoped push sender is not the designated writer",
                    SelectiveReplicationErrorCode::WrongDesignatedWriter,
                    false);
            }
            for (std::size_t i = 0u; i < request.batches.size(); ++i) {
                SelectiveReplicationErrorCode validation_error =
                    SelectiveReplicationErrorCode::None;
                std::string validation_message;
                if (!validate_scoped_batch_for_descriptor(
                        request.batches[i], request.descriptor,
                        validation_error, validation_message)) {
                    return scoped_push_failure(
                        out.scope_id,
                        out.scope_id.empty()
                            ? 0u : scoped_applied_sequence(out.scope_id),
                        validation_message, validation_error, false);
                }
            }
            try {
                (void)SelectiveReplicationProtocolCodec::encode_push_request(
                    request);
            } catch (const std::exception& error) {
                return scoped_push_failure(
                    out.scope_id,
                    out.scope_id.empty()
                        ? 0u : scoped_applied_sequence(out.scope_id),
                    error.what(),
                    SelectiveReplicationErrorCode::ScopeDescriptorMismatch,
                    false);
            }
            if (request.cancel_token.is_cancellation_requested()) {
                return scoped_push_failure(
                    out.scope_id, scoped_applied_sequence(out.scope_id),
                    "scoped push cancelled",
                    SelectiveReplicationErrorCode::Cancelled, true);
            }
            Connection::SyncApplyNotification notification;
            std::size_t applied_batches = 0u;
            std::size_t applied_ops = 0u;
            std::vector<std::string> affected_dbi_names;
            {
                const Connection::SyncApplyWriteGuard sync_apply_guard =
                    m_conn->sync_apply_write_guard();
                auto txn = m_conn->transaction(TransactionMode::WRITABLE);
                MetaStore meta(m_conn->env_handle());
                meta.open(txn.handle());
                ReceiverReplicationModeStore mode(m_conn->env_handle());
                mode.open(txn.handle());
                ReceiverReplicationModeState existing_mode;
                const bool has_mode = mode.get(
                    txn.handle(), request.db_id, existing_mode);
                if ((!has_mode && !read_applied_cursor(
                         txn.handle(), SyncCursor()).last_seq_by_origin.empty()) ||
                    !mode.claim_selective(txn.handle(), request.db_id,
                                          out.scope_id)) {
                    txn.rollback();
                    return scoped_push_failure(
                        out.scope_id, scoped_applied_sequence(out.scope_id),
                        "receiver already uses full-global raw replication",
                        SelectiveReplicationErrorCode::ReceiverModeConflict,
                        false);
                }

                SelectiveReplicationStore scopes(m_conn->env_handle());
                scopes.open(txn.handle());
                try {
                    validate_selective_descriptor_for_apply(
                        txn.handle(), request.descriptor);
                    scopes.register_or_verify(txn.handle(), request.descriptor);
                } catch (const std::exception& error) {
                    txn.rollback();
                    return scoped_push_failure(
                        out.scope_id, scoped_applied_sequence(out.scope_id),
                        error.what(),
                        SelectiveReplicationErrorCode::ScopeDescriptorMismatch,
                        false);
                }

                ScopedProgressStore progress(m_conn->env_handle());
                ScopedChangeLogStore history(m_conn->env_handle());
                progress.open(txn.handle());
                history.open(txn.handle());
                std::uint64_t last = progress.last_sequence(
                    txn.handle(), out.scope_id);
                for (std::size_t i = 0u; i < request.batches.size(); ++i) {
                    if (request.cancel_token.is_cancellation_requested()) {
                        txn.rollback();
                        return scoped_push_failure(
                            out.scope_id,
                            scoped_applied_sequence(out.scope_id),
                            "scoped push cancelled",
                            SelectiveReplicationErrorCode::Cancelled, true);
                    }
                    const ScopedChangeBatch& scoped = request.batches[i];
                    SelectiveReplicationErrorCode validation_error =
                        SelectiveReplicationErrorCode::None;
                    std::string validation_message;
                    if (!validate_scoped_batch_for_descriptor(
                            scoped, request.descriptor, validation_error,
                            validation_message)) {
                        txn.rollback();
                        return scoped_push_failure(
                            out.scope_id,
                            scoped_applied_sequence(out.scope_id),
                            validation_message, validation_error, false);
                    }
                    const ChangeBatch raw = make_raw_change_batch(scoped);
                    const std::vector<std::uint8_t> encoded =
                        ChangeBatchCodec::encode(raw);
                    if (scoped.scope_sequence <= last) {
                        std::vector<std::uint8_t> existing;
                        if (!history.get(txn.handle(), out.scope_id,
                                         scoped.scope_sequence, existing) ||
                            existing != encoded) {
                            txn.rollback();
                            return scoped_push_failure(
                                out.scope_id,
                                scoped_applied_sequence(out.scope_id),
                                "scoped duplicate does not match durable history",
                                SelectiveReplicationErrorCode::ScopedSequenceGap,
                                false);
                        }
                        continue;
                    }
                    if (scoped.scope_sequence != last + 1u) {
                        txn.rollback();
                        return scoped_push_failure(
                            out.scope_id,
                            scoped_applied_sequence(out.scope_id),
                            "scoped sequence gap",
                            SelectiveReplicationErrorCode::ScopedSequenceGap,
                            true);
                    }
                    ApplyOutcome preflight = make_apply_outcome(
                        ApplyResult::Applied, raw, last);
                    std::vector<BatchDbiFlags> batch_dbis;
                    if (!collect_batch_dbi_flags(
                            raw, batch_dbis, &preflight)) {
                        txn.rollback();
                        return scoped_push_failure(
                            out.scope_id,
                            scoped_applied_sequence(out.scope_id),
                            apply_conflict_message(preflight),
                            SelectiveReplicationErrorCode::OutOfScopeOperation,
                            false);
                    }
                    ApplyCache dbi_cache;
                    if (!preflight_batch_user_dbis(
                            txn.handle(), batch_dbis, dbi_cache, &preflight)) {
                        txn.rollback();
                        return scoped_push_failure(
                            out.scope_id,
                            scoped_applied_sequence(out.scope_id),
                            apply_conflict_message(preflight),
                            SelectiveReplicationErrorCode::ScopeDescriptorMismatch,
                            false);
                    }
                    for (std::size_t op_index = 0u;
                         op_index < raw.ops.size(); ++op_index) {
                        if (!apply_one_op(txn.handle(), raw.ops[op_index], dbi_cache)) {
                            txn.rollback();
                            return scoped_push_failure(out.scope_id, scoped_applied_sequence(out.scope_id),
                                "physical_key_mismatch", SelectiveReplicationErrorCode::ScopeDescriptorMismatch, false);
                        }
                        add_unique_dbi_name(
                            affected_dbi_names, raw.ops[op_index].dbi_name);
                    }
                    history.append(txn.handle(), out.scope_id,
                                   scoped.scope_sequence, encoded);
                    progress.set_last_sequence(txn.handle(), out.scope_id,
                                               scoped.scope_sequence);
                    last = scoped.scope_sequence;
                    ++applied_batches;
                    applied_ops += raw.ops.size();
                }
                txn.commit();
                out.receiver_sequence = last;
                if (applied_batches != 0u) {
                    notification = m_conn->mark_sync_apply_committed(
                        applied_batches, applied_ops, affected_dbi_names);
                }
            }
            m_conn->notify_sync_apply_observers(notification);
            return out;
        }

        /// \brief Builds a descriptor-bound scoped push from local retained
        /// history. Only the designated writer can produce this request.
        /// \param scope_id Registered scope owned by this writer.
        /// \param from_sequence First sequence to include; zero selects no batches.
        /// \param to_sequence Inclusive end, clamped to the tail; zero selects the tail.
        /// \return Owned request, with no batches for an empty range.
        /// \throws std::logic_error For an unknown scope or a non-designated sender.
        /// \throws std::runtime_error If requested history is missing or discontinuous.
        ScopedPushRequest make_scoped_push_request(
                const std::string& scope_id, std::uint64_t from_sequence,
                std::uint64_t to_sequence = 0u) const {
            ScopedPushRequest request;
            request.db_id = db_uuid();
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            MetaStore meta(m_conn->env_handle());
            meta.open(txn.handle());
            request.sender = meta.get_node_id(txn.handle());
            SelectiveReplicationStore scopes(m_conn->env_handle());
            if (!scopes.open_existing(txn.handle()) ||
                !scopes.get(txn.handle(), scope_id, request.descriptor)) {
                throw std::logic_error("selective scope is not registered");
            }
            if (compare_node_id(request.sender,
                                request.descriptor.designated_writer_origin) != 0) {
                throw std::logic_error(
                    "only the designated writer can send scoped history");
            }
            ScopedProgressStore progress(m_conn->env_handle());
            ScopedChangeLogStore history(m_conn->env_handle());
            const std::uint64_t tail = progress.open_existing(txn.handle())
                ? progress.last_sequence(txn.handle(), scope_id) : 0u;
            if (to_sequence == 0u || to_sequence > tail) to_sequence = tail;
            if (from_sequence == 0u || from_sequence > to_sequence) {
                return request;
            }
            if (!history.open_existing(txn.handle())) {
                throw std::runtime_error("scoped history is not retained");
            }
            for (std::uint64_t sequence = from_sequence;; ++sequence) {
                std::vector<std::uint8_t> bytes;
                if (!history.get(txn.handle(), scope_id, sequence, bytes)) {
                    throw std::runtime_error(
                        "scoped history has a gap at sequence " +
                        std::to_string(sequence));
                }
                request.batches.push_back(make_scoped_change_batch(
                    scope_id, ChangeBatchCodec::decode_exact(bytes)));
                if (sequence == to_sequence) break;
            }
            return request;
        }

        /// \brief Handles an incremental pull or explicitly configured
        /// full-snapshot export request.
        /// \details An incremental pull with an empty \c request.have starts
        /// at sequence one; missing history can require recovery.
        /// This is not a full database snapshot. Non-empty cursors still
        /// consider all known origins so newly discovered origins and
        /// multi-origin pagination are not stranded. Validates
        /// \c request.db_id against the local \c db_uuid; mismatched peers
        /// receive an empty response with \c ok=false.
        /// \c has_more is set to \c true when the loop stopped because of
        /// \c request.max_batches or the soft page budget
        /// \c request.max_bytes rather than running out of changelog entries.
        /// A single retained batch may exceed \c max_bytes but is rejected
        /// when it exceeds \c request.max_single_batch_bytes. Full snapshots
        /// require an empty receiver cursor. ManifestOnly uses the configured
        /// manifest; CompleteUserDatabase inventories all named user DBIs.
        /// Both materialize stable, bounded source pages, while import remains
        /// a separate lifecycle operation. Incremental pulls read identity,
        /// progress and history in one managed snapshot, released before
        /// returning the response. No caller transaction is reused.
        /// \param request Peer identity, progress and page limits.
        /// \return Owned page or a protocol error.
        /// \throws std::logic_error If the connection refuses read admission.
        PullResponse handle_pull(const PullRequest& request) {
            SnapshotStart start(*this);
            auto response = pull_reply(request, start);
            start.issued();
            return response;
        }

    private:
        PullResponse pull_reply(const PullRequest& request, SnapshotStart& start) {
            if (compare_node_id(request.db_id, NodeId{}) == 0) {
                return pull_db_id_mismatch();
            }
            {
                auto read = m_conn->transaction(TransactionMode::READ_ONLY);
                MDBX_txn* txn = read.handle();
                if (compare_node_id(request.db_id, read_db_uuid(txn)) != 0) {
                    return pull_db_id_mismatch();
                }
                if (!request.request_full_snapshot) {
                    return pull_changelog_page(txn, open_changelog_ro(txn), request);
                }
            }
            // Full export owns its materialization transaction.
            return handle_full_snapshot_pull(request, start, false, nullptr, &request.cancel_token);
        }

    public:
        /// \brief Returns retained changelog batches newer than
        /// \c request.have.
        /// \details An empty \c request.have starts at sequence one for all
        /// known origins. This is not a full database snapshot.
        /// Non-empty cursors filter each origin
        /// independently and still include origins missing from the cursor.
        /// Each origin is sought at the next requested sequence so previously
        /// applied values need not be decoded.
        /// Sets \c has_more=true when the walk stopped because of
        /// \c request.max_batches or the soft page budget
        /// \c request.max_bytes. A single retained batch may exceed
        /// \c max_bytes but is rejected when it exceeds
        /// \c request.max_single_batch_bytes.
        /// This low-level reader does not check the database id. Use handle_pull()
        /// for database validation and an engine-owned read transaction.
        /// \param txn Borrowed active transaction on this environment.
        /// \param dbi Changelog DBI open in the same snapshot.
        /// \param request Incremental cursor and page limits.
        /// \return Owned page or protocol error. Full snapshot requests are rejected.
        /// \throws std::invalid_argument If the incremental transaction is null or foreign.
        PullResponse pull_changelog_page(MDBX_txn* txn, MDBX_dbi dbi,
                                        const PullRequest& request) {
            PullResponse out;
            if (request.request_full_snapshot) {
                out.ok = false;
                out.error =
                    "request_full_snapshot is not handled by pull_changelog_page";
                out.error_code =
                    SyncResponseErrorCode::UnsupportedFullSnapshot;
                return out;
            }
            txn = checked_external_txn(txn, "SyncEngine::pull_changelog_page");
            out.remote_have = read_applied_cursor(txn, out.remote_have);
            out.remote_tail = collect_known_tail(txn, dbi);
            out.remote_tail_known = true;
            for (const auto& origin : out.remote_tail.last_seq_by_origin) {
                if (!request_has_retained_start(txn, dbi, origin, request, out)) {
                    return out;
                }
            }
            std::size_t total_bytes = 0;
            bool truncated = false;
            for (const auto& origin : out.remote_tail.last_seq_by_origin) {
                if (origin_is_at_tail(origin, request)) {
                    continue;
                }
                if (pull_origin_batches(txn, dbi, origin,
                                        request, out, total_bytes)) {
                    if (!out.ok) {
                        return out;
                    }
                    truncated = true;
                    break;
                }
            }
            out.has_more = truncated;
            return out;
        }

        /// \brief Handles a push request: applies each batch in order.
        /// \details Atomic: when \c apply_batch returns \c Conflict for any
        /// batch, the transaction is rolled back (no partial commit) and
        /// \c ok is set to \c false. Validates \c request.db_id against the
        /// local \c db_uuid; mismatched peers receive \c ok=false with no
        /// side effects.
        /// The engine owns the writer. Notification and cursor lookup follow
        /// commit; a lost response does not imply rollback.
        /// \param request Database identity and ordered raw batches.
        /// \return Status and receiver cursor, read separately after commit or rejection.
        /// \throws MdbxException On a storage failure, including post-commit cursor reads.
        PushResponse handle_push(const PushRequest& request) {
            return apply_raw_page(request, nullptr);
        }

    private:
        PushResponse apply_raw_page(const PushRequest& request, const NodeId* bootstrap_source) {
            PushResponse out;
            if (!db_id_matches(request.db_id)) {
                out.ok = false;
                out.error = "db_id mismatch";
                out.error_code = SyncResponseErrorCode::DbIdMismatch;
                out.receiver_have = applied_cursor();
                return out;
            }
            Connection::SyncApplyNotification notification;
            std::size_t applied_batches = 0;
            std::size_t applied_ops = 0;
            std::vector<std::string> affected_dbi_names;
            {
                const Connection::SyncApplyWriteGuard sync_apply_guard =
                    m_conn->sync_apply_write_guard();
                auto txn = m_conn->transaction(TransactionMode::WRITABLE);
                if (bootstrap_source != nullptr &&
                    !verify_raw_baseline(txn.handle(), *bootstrap_source, &request)) {
                    throw std::logic_error("raw bootstrap position was lost before apply");
                }
                for (const ChangeBatch& batch : request.batches) {
                    const ApplyOutcome outcome =
                        apply_batch_ex(txn.handle(), batch);
                    if (outcome.result == ApplyResult::Conflict) {
                        txn.rollback();
                        out.ok = false;
                        out.error = apply_conflict_message(outcome);
                        out.error_code = SyncResponseErrorCode::ApplyConflict;
                        out.error_retryable =
                            outcome.conflict_reason ==
                                ApplyConflictReason::SequenceGap;
                        out.receiver_have = applied_cursor();
                        return out;
                    }
                    if (outcome.result == ApplyResult::Applied &&
                        !batch.ops.empty()) {
                        ++applied_batches;
                        applied_ops += batch.ops.size();
                        for (std::size_t i = 0; i < batch.ops.size(); ++i) {
                            add_unique_dbi_name(affected_dbi_names,
                                                batch.ops[i].dbi_name);
                        }
                    }
                }
                if (bootstrap_source != nullptr) {
                    record_raw_baseline(txn.handle(), *bootstrap_source);
                }
                txn.commit();
                if (applied_batches != 0u) {
                    notification =
                        m_conn->mark_sync_apply_committed(applied_batches,
                                                          applied_ops,
                                                          affected_dbi_names);
                }
            }
            m_conn->notify_sync_apply_observers(notification);
            out.ok = true;
            out.receiver_have = applied_cursor();
            return out;
        }

    public:
        /// \brief Returns the current applied cursor across all known origins.
        /// \return Owned raw receiver positions from a managed read snapshot, not
        /// the local changelog tail or any logical delivery frontier.
        SyncCursor applied_cursor() const {
            SyncCursor cur;
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            return read_applied_cursor(txn.handle(), cur);
        }

        /// \brief Reads the applied cursor using the caller-supplied txn.
        /// \details Reuses the caller's snapshot, including any uncommitted changes
        /// visible to that writer, instead of opening a second transaction.
        /// \param txn Borrowed active transaction on this environment.
        /// \return Owned raw receiver positions visible in that transaction.
        /// \throws std::invalid_argument If the transaction is null or foreign.
        SyncCursor applied_cursor(MDBX_txn* txn) const {
            txn = checked_external_txn(txn, "SyncEngine::applied_cursor");
            SyncCursor cur;
            return read_applied_cursor(txn, cur);
        }

        /// \brief Builds a \c PushRequest that carries every local batch with
        /// \c seq in \c [from_seq, to_seq] (inclusive).
        /// \details Hides the system stores from callers: example code and
        /// future transports can call this instead of touching
        /// \c MetaStore / \c ChangeLogStore directly. The sender is always
        /// the local node id (derived from \c _mdbxc_meta); sending batches
        /// of other origins is not supported at this layer.
        ///
        /// Opens its own short-lived read-only transaction on the bound
        /// connection. The caller must not have another active transaction
        /// for the same connection on the current thread. Right after a writable
        /// commit is fine.
        /// \param from_seq First \c seq to include (use 1 to send from the
        /// beginning; use the peer's \c applied_cursor + 1 to send a delta).
        /// \param to_seq Last \c seq to include (use 0 to send up to the
        /// current local tail, inclusive).
        /// \return A \c PushRequest ready to send to the peer. Empty
        /// \c batches for an empty range. An explicit end beyond the retained
        /// tail is a gap, not an instruction to truncate.
        /// \throws std::runtime_error if the requested range is not
        /// contiguous in the local changelog (a hole means pruning,
        /// corruption, or a wrong origin).
        /// \throws MdbxException on database error.
        PushRequest make_push_request(std::uint64_t from_seq,
                                      std::uint64_t to_seq) const {
            PushRequest req;
            req.db_id  = db_uuid();
            if (to_seq != 0 && to_seq < from_seq) return req;
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            MetaStore meta(m_conn->env_handle());
            meta.open(txn.handle());
            ChangeLogStore log(m_conn->env_handle());
            log.open(txn.handle());
            req.sender = meta.get_node_id(txn.handle());
            if (to_seq == 0) {
                to_seq = meta.get_local_seq(txn.handle());
            }
            if (to_seq < from_seq) return req;
            std::vector<std::uint8_t> buf;
            for (std::uint64_t s = from_seq;; ++s) {
                if (!log.get(txn.handle(), req.sender, s, buf)) {
                    throw std::runtime_error(
                        "SyncEngine::make_push_request: changelog gap at seq " +
                        std::to_string(s) +
                        " (pruning, corruption, or wrong origin)");
                }
                req.batches.push_back(ChangeBatchCodec::decode_exact(buf));
                if (s == to_seq) break;
            }
            return req;
        }

    private:
#include "raw_baseline.ipp"

        static ScopedPullResponse scoped_pull_failure(
                const std::string& error,
                SelectiveReplicationErrorCode error_code,
                bool retryable) {
            ScopedPullResponse response;
            response.ok = false;
            response.error = error;
            response.error_code = error_code;
            response.error_retryable = retryable;
            return response;
        }

        static ScopedPushResponse scoped_push_failure(
                const std::string& scope_id,
                std::uint64_t receiver_sequence,
                const std::string& error,
                SelectiveReplicationErrorCode error_code,
                bool retryable) {
            ScopedPushResponse response;
            response.scope_id = scope_id;
            response.receiver_sequence = receiver_sequence;
            response.ok = false;
            response.error = error;
            response.error_code = error_code;
            response.error_retryable = retryable;
            return response;
        }

        static bool scoped_pull_response_is_encodable(
                const ScopedPullResponse& response) {
            try {
                (void)SelectiveReplicationProtocolCodec::encode_pull_response(
                    response);
                return true;
            } catch (const std::length_error&) {
                return false;
            }
        }

        static void set_logical_delivery_acknowledgement_failure(
                LogicalDeliveryAcknowledgement& acknowledgement,
                const std::string& error,
                bool retryable,
                const CodecBounds* bounds) {
            acknowledgement.ok = false;
            acknowledgement.retryable = retryable;
            acknowledgement.error =
                bounded_logical_delivery_acknowledgement_error(error, bounds);
        }

        struct CursorGuard {
            explicit CursorGuard(MDBX_cursor* cursor) : raw(cursor) {}
            ~CursorGuard() { if (raw) mdbx_cursor_close(raw); }
            CursorGuard(const CursorGuard&) = delete;
            CursorGuard& operator=(const CursorGuard&) = delete;

            MDBX_cursor* raw;
        };

        static bool is_reserved_snapshot_dbi(const std::string& name) {
            return name.size() >= 7u &&
                name.compare(0u, 7u, "_mdbxc_") == 0;
        }

        static void validate_full_snapshot_export_options(
                const FullSnapshotExportOptions& options) {
            switch (options.replacement_scope) {
                case FullSnapshotScope::ManifestOnly:
                case FullSnapshotScope::CompleteUserDatabase:
                    break;
                default:
                    throw std::invalid_argument(
                        "invalid full snapshot replacement scope");
            }
            if (options.replacement_scope ==
                    FullSnapshotScope::CompleteUserDatabase &&
                !options.manifest.empty()) {
                throw std::invalid_argument(
                    "complete full snapshot export enumerates its manifest");
            }
            if (options.replacement_scope == FullSnapshotScope::ManifestOnly &&
                options.manifest.empty()) {
                return;
            }
            if (options.max_materialized_operations == 0u ||
                options.max_materialized_bytes == 0u ||
                options.max_active_sessions == 0u ||
                options.session_idle_timeout <= std::chrono::seconds::zero()) {
                throw std::invalid_argument(
                    "full snapshot export limits must be non-zero");
            }
            for (std::size_t i = 0u; i < options.manifest.size(); ++i) {
                const FullSnapshotManifestEntry& entry = options.manifest[i];
                if (entry.dbi_name.empty() ||
                    is_reserved_snapshot_dbi(entry.dbi_name)) {
                    throw std::invalid_argument(
                        "full snapshot manifest contains a reserved or empty DBI");
                }
                if (i != 0u &&
                    options.manifest[i - 1u].dbi_name >= entry.dbi_name) {
                    throw std::invalid_argument(
                        "full snapshot manifest must be sorted and unique");
                }
            }
        }

        static bool full_snapshot_export_is_configured(
                const FullSnapshotExportOptions& options) {
            return options.replacement_scope ==
                FullSnapshotScope::CompleteUserDatabase ||
                !options.manifest.empty();
        }

        using RawTableStats = std::map<std::string, MDBX_stat>;

        std::vector<FullSnapshotManifestEntry>
        enumerate_user_snapshot_manifest(MDBX_txn* txn, RawTableStats* stats = nullptr) const {
            std::vector<FullSnapshotManifestEntry> manifest;
            struct Inventory {
                std::vector<FullSnapshotManifestEntry>& entries;
                RawTableStats* stats;
                std::exception_ptr error;
            } inventory{manifest, stats, {}};
            const auto collect = [](void* ctx, const MDBX_txn*, const MDBX_val* key, MDBX_db_flags_t flags,
                                    const MDBX_stat* stat, MDBX_dbi) noexcept -> int {
                auto& output = *static_cast<Inventory*>(ctx);
                try {
                    FullSnapshotManifestEntry entry;
                    entry.dbi_name.assign(static_cast<const char*>(key->iov_base), key->iov_len);
                    if (output.stats != nullptr) {
                        output.stats->emplace(entry.dbi_name, *stat);
                    }
                    if (!is_reserved_snapshot_dbi(entry.dbi_name)) {
                        entry.dbi_flags = persistent_dbi_flags(static_cast<std::uint32_t>(flags));
                        output.entries.push_back(std::move(entry));
                    }
                    return MDBX_SUCCESS;
                } catch (...) {
                    output.error = std::current_exception();
                    return MDBX_RESULT_TRUE;
                }
            };
            const int rc = mdbx_enumerate_tables(txn, collect, &inventory);
            if (inventory.error) std::rethrow_exception(inventory.error);
            check_mdbx(rc, "Full snapshot failed to enumerate named tables");
            std::sort(manifest.begin(), manifest.end(),
                [](const FullSnapshotManifestEntry& left,
                   const FullSnapshotManifestEntry& right) {
                    return left.dbi_name < right.dbi_name;
                });
            return manifest;
        }

        static std::uint64_t snapshot_materialized_bytes_for(
                const std::string& dbi_name,
                const MDBX_val& key,
                const MDBX_val& value) {
            const std::uint64_t max =
                (std::numeric_limits<std::uint64_t>::max)();
            if (dbi_name.size() > max || key.iov_len > max || value.iov_len > max) {
                throw std::length_error("full snapshot materialization size overflow");
            }
            const std::uint64_t name_size =
                static_cast<std::uint64_t>(dbi_name.size());
            const std::uint64_t key_size = static_cast<std::uint64_t>(key.iov_len);
            const std::uint64_t value_size = static_cast<std::uint64_t>(value.iov_len);
            const std::uint64_t operation_size =
                static_cast<std::uint64_t>(sizeof(ChangeOp));
            if (operation_size > max - name_size ||
                key_size > max - name_size - operation_size ||
                value_size > max - name_size - operation_size - key_size) {
                throw std::length_error("full snapshot materialization size overflow");
            }
            return name_size + operation_size + key_size + value_size;
        }

        static void append_full_snapshot_operation(
                FullSnapshotSession& session,
                MaterializationBudget& budget,
                const std::string& dbi_name,
                std::uint32_t dbi_flags,
                ChangeOpType op_type,
                const MDBX_val* key,
                const MDBX_val* value) {
            MDBX_val empty = { nullptr, 0u };
            const MDBX_val& actual_key = key == nullptr ? empty : *key;
            const MDBX_val& actual_value = value == nullptr ? empty : *value;
            // A structural violation cannot be repaired by paging. Reject
            // before copying the payload or publishing any continuation.
            const CodecBounds bounds;
            if (dbi_name.size() > bounds.max_dbi_name_len ||
                actual_key.iov_len > bounds.max_storage_key_len ||
                actual_value.iov_len > bounds.max_value_len) {
                throw std::length_error(
                    "full snapshot DBI, key or value exceeds codec bounds: " + dbi_name);
            }
            const std::uint64_t add = snapshot_materialized_bytes_for(
                dbi_name, actual_key, actual_value);
            budget.consume(1u, add, "full snapshot exceeds materialization budget");

            ChangeOp op;
            op.op_type = op_type;
            op.dbi_name = dbi_name;
            op.dbi_flags = dbi_flags;
            if (actual_key.iov_len != 0u) {
                const std::uint8_t* bytes =
                    static_cast<const std::uint8_t*>(actual_key.iov_base);
                op.storage_key.assign(bytes, bytes + actual_key.iov_len);
            }
            if (actual_value.iov_len != 0u) {
                const std::uint8_t* bytes =
                    static_cast<const std::uint8_t*>(actual_value.iov_base);
                op.value.assign(bytes, bytes + actual_value.iov_len);
            }
            session.operations.push_back(std::move(op));
        }

        static void throw_if_cancelled(const CancellationToken* cancel_token) {
            if (cancel_token != nullptr &&
                cancel_token->is_cancellation_requested()) {
                throw FullSnapshotCancelled();
            }
        }

        static std::string make_full_snapshot_id() {
            // The materialization does not survive a source restart, and a
            // continuation must never fall back to a reused process counter.
            unsigned char bytes[16];
#if defined(MDBXC_TEST_SNAPSHOT_RANDOM_BYTES)
            MDBXC_TEST_SNAPSHOT_RANDOM_BYTES(bytes, sizeof(bytes));
#else
            mdbxc::detail::os_random_bytes(bytes, sizeof(bytes));
#endif
            constexpr char hex[] = "0123456789abcdef";
            std::string id(32u, '0'); // 128 bits, encoded as opaque ASCII.
            for (std::size_t i = 0u; i < sizeof(bytes); ++i) {
                id[2u * i] = hex[bytes[i] >> 4u];
                id[2u * i + 1u] = hex[bytes[i] & 0x0fu];
            }
            return id;
        }

        void prune_expired_full_snapshot_sessions_locked() {
            const std::chrono::steady_clock::time_point now =
                std::chrono::steady_clock::now();
            std::map<std::string,
                     std::shared_ptr<FullSnapshotSession>>::iterator it =
                m_full_snapshot_sessions.begin();
            while (it != m_full_snapshot_sessions.end()) {
                if (!it->second->issued) {
                    ++it;
                    continue;
                }
                const std::chrono::steady_clock::duration idle =
                    now - it->second->last_access;
                if (idle >= m_full_snapshot_options.session_idle_timeout) {
                    m_full_snapshot_sessions.erase(it++);
                } else {
                    ++it;
                }
            }
        }

        bool has_persistent_logical_state(MDBX_txn* txn) const {
            MDBX_env* env = m_conn->env_handle();
            return SchemaRegistryStore(env).has_entries(txn) ||
                   LogicalDeliveryStore(env).has_persistent_state(txn) ||
                   LogicalDeliveryOrderStore(env).has_entries(txn) ||
                   LogicalJournalStore(env).has_persistent_state(txn) ||
                   LogicalOutboxStore(env).has_persistent_state(txn) ||
                   existing_user_dbi_has_entries(txn, "_mdbxc_logical_dbi_bindings");
        }

        void require_raw_only_complete_snapshot_source(MDBX_txn* txn) const {
            try {
                if (has_persistent_logical_state(txn)) {
                    throw FullSnapshotLogicalStateUnsupported();
                }
            } catch (const FullSnapshotLogicalStateUnsupported&) {
                throw;
            } catch (const std::exception& e) {
                throw FullSnapshotLogicalStateUnsupported(
                    std::string(
                        "complete full snapshot cannot validate persistent logical-sync state: ") +
                    e.what());
            }
        }

        void reject_versioned_full_snapshot_manifest(
                MDBX_txn* txn,
                const std::vector<FullSnapshotManifestEntry>& manifest) const {
            VersionedDbiStore registry(m_conn->env_handle());
            for (std::size_t i = 0u; i < manifest.size(); ++i) {
                if (registry.contains(txn, manifest[i].dbi_name)) {
                    throw FullSnapshotVersionedDbiUnsupported(
                        manifest[i].dbi_name);
                }
            }
        }

        void collect_logical_recovery_baseline(
                MDBX_txn* txn,
                FullSnapshotSession& session,
                MaterializationBudget& budget,
                const CancellationToken* cancel_token) const {
            SchemaRegistryStore schemas(m_conn->env_handle());
            LogicalDeliveryStore delivery(m_conn->env_handle());
            LogicalDeliveryOrderStore order(m_conn->env_handle());
            LogicalOutboxStore outbox(m_conn->env_handle());
            session.logical_recovery_baseline.source_node_id =
                session.source_node_id;
            session.logical_recovery_baseline.source_db_uuid =
                session.source_db_uuid;
            session.logical_recovery_baseline.snapshot_id = session.snapshot_id;
            budget.consume(0u,
                logical_recovery_baseline_header_bytes(
                    session.logical_recovery_baseline),
                "logical recovery baseline exceeds materialization budget");
            schemas.for_each_entry(txn,
                [&session, &budget, cancel_token](
                        const LogicalSchemaRegistryEntry& entry) {
                    throw_if_cancelled(cancel_token);
                    budget.consume(1u, logical_recovery_schema_bytes(entry),
                        "logical recovery baseline exceeds materialization budget");
                    session.logical_recovery_baseline.schemas.push_back(entry);
                });
            delivery.for_each_marker(txn,
                [&session, &budget, cancel_token](
                        const LogicalDeliveryMarkerInfo& marker) {
                    throw_if_cancelled(cancel_token);
                    budget.consume(1u, logical_recovery_marker_bytes(marker),
                        "logical recovery baseline exceeds materialization budget");
                    session.logical_recovery_baseline.delivery_markers.push_back(marker);
                });
            delivery.for_each_watermark(txn,
                [&session, &budget, cancel_token](
                        const LogicalDeliveryWatermarkInfo& watermark) {
                    throw_if_cancelled(cancel_token);
                    budget.consume(1u, logical_recovery_watermark_bytes(watermark),
                        "logical recovery baseline exceeds materialization budget");
                    session.logical_recovery_baseline.delivery_watermarks.push_back(
                        watermark);
                });
            order.for_each_entry(txn,
                [&session, &budget, cancel_token](
                        const LogicalDeliveryOrderEntry& entry) {
                    throw_if_cancelled(cancel_token);
                    budget.consume(1u, logical_recovery_order_bytes(entry),
                        "logical recovery baseline exceeds materialization budget");
                    session.logical_recovery_baseline.delivery_order.push_back(entry);
                });
            outbox.for_each_pending(txn, session.source_db_uuid,
                session.requester,
                [&session, &budget, cancel_token](
                        const LogicalDeliveryEnvelope& envelope) {
                    throw_if_cancelled(cancel_token);
                    budget.consume(1u, logical_recovery_outbox_bytes(envelope),
                        "logical recovery baseline exceeds materialization budget");
                    session.logical_recovery_baseline.source_outbox_pending.push_back(
                        envelope);
                });
            session.logical_recovery_baseline.source_outbox_known_tail =
                outbox.known_tail(txn, session.source_db_uuid,
                                  session.requester);
        }

        static void add_logical_recovery_baseline_bytes(
                std::uint64_t& total,
                std::size_t additional) {
            const std::uint64_t max =
                (std::numeric_limits<std::uint64_t>::max)();
            if (additional > max || total > max -
                    static_cast<std::uint64_t>(additional)) {
                throw std::length_error(
                    "logical recovery baseline size overflow");
            }
            total += static_cast<std::uint64_t>(additional);
        }

        static void add_logical_recovery_baseline_element_bytes(
                std::uint64_t& total,
                std::size_t count,
                std::size_t element_size) {
            const std::uint64_t max =
                (std::numeric_limits<std::uint64_t>::max)();
            const std::uint64_t element_count =
                static_cast<std::uint64_t>(count);
            const std::uint64_t bytes_per_element =
                static_cast<std::uint64_t>(element_size);
            if (bytes_per_element != 0u &&
                element_count > max / bytes_per_element) {
                throw std::length_error(
                    "logical recovery baseline size overflow");
            }
            const std::uint64_t additional =
                element_count * bytes_per_element;
            if (total > max - additional) {
                throw std::length_error(
                    "logical recovery baseline size overflow");
            }
            total += additional;
        }

        static std::uint64_t logical_recovery_schema_bytes(
                const LogicalSchemaRegistryEntry& entry) {
            std::uint64_t bytes = 0u;
            add_logical_recovery_baseline_bytes(bytes,
                                                sizeof(LogicalSchemaRegistryEntry));
            add_logical_recovery_baseline_element_bytes(bytes,
                entry.record.dbi_names.size(), sizeof(std::string));
            add_logical_recovery_baseline_bytes(bytes, entry.schema_id.size());
            add_logical_recovery_baseline_bytes(bytes,
                                                entry.record.dbi_name.size());
            for (std::size_t i = 0u; i < entry.record.dbi_names.size(); ++i) {
                add_logical_recovery_baseline_bytes(bytes,
                    entry.record.dbi_names[i].size());
            }
            return bytes;
        }

        static std::uint64_t logical_recovery_marker_bytes(
                const LogicalDeliveryMarkerInfo& marker) {
            std::uint64_t bytes = 0u;
            add_logical_recovery_baseline_bytes(bytes,
                                                sizeof(LogicalDeliveryMarkerInfo));
            add_logical_recovery_baseline_bytes(bytes, marker.frame_id.size());
            add_logical_recovery_baseline_bytes(bytes,
                                                marker.encoded_frame.size());
            return bytes;
        }

        static std::uint64_t logical_recovery_outbox_bytes(
                const LogicalDeliveryEnvelope& envelope) {
            const std::vector<std::uint8_t> encoded =
                LogicalDeliveryEnvelopeCodec::encode(envelope);
            std::uint64_t bytes = 0u;
            add_logical_recovery_baseline_bytes(bytes,
                                                sizeof(LogicalDeliveryEnvelope));
            add_logical_recovery_baseline_element_bytes(bytes,
                envelope.frame.changes.size(), sizeof(LogicalChange));
            add_logical_recovery_baseline_bytes(bytes, encoded.size());
            return bytes;
        }

        static std::uint64_t logical_recovery_watermark_bytes(
                const LogicalDeliveryWatermarkInfo&) {
            return sizeof(LogicalDeliveryWatermarkInfo);
        }

        static std::uint64_t logical_recovery_order_bytes(
                const LogicalDeliveryOrderEntry&) {
            return sizeof(LogicalDeliveryOrderEntry);
        }

        static std::uint64_t logical_recovery_baseline_header_bytes(
                const LogicalRecoveryBaseline& baseline) {
            std::uint64_t bytes = 0u;
            add_logical_recovery_baseline_bytes(bytes,
                                                sizeof(LogicalRecoveryBaseline));
            add_logical_recovery_baseline_bytes(bytes, baseline.snapshot_id.size());
            return bytes;
        }

        static std::uint64_t logical_recovery_baseline_entry_count(
                const LogicalRecoveryBaseline& baseline) {
            const std::uint64_t max =
                (std::numeric_limits<std::uint64_t>::max)();
            const std::size_t counts[] = {
                baseline.schemas.size(),
                baseline.delivery_markers.size(),
                baseline.delivery_watermarks.size(),
                baseline.delivery_order.size(),
                baseline.source_outbox_pending.size()
            };
            std::uint64_t total = 0u;
            for (std::size_t i = 0u; i < sizeof(counts) / sizeof(counts[0]); ++i) {
                if (counts[i] > max || total > max -
                        static_cast<std::uint64_t>(counts[i])) {
                    throw std::length_error("logical recovery baseline size overflow");
                }
                total += static_cast<std::uint64_t>(counts[i]);
            }
            return total;
        }

        static std::uint64_t logical_recovery_baseline_bytes(
                const LogicalRecoveryBaseline& baseline) {
            std::uint64_t bytes = logical_recovery_baseline_header_bytes(baseline);
            for (std::size_t i = 0u; i < baseline.schemas.size(); ++i) {
                const std::uint64_t entry_bytes =
                    logical_recovery_schema_bytes(baseline.schemas[i]);
                if (bytes > (std::numeric_limits<std::uint64_t>::max)() -
                        entry_bytes) {
                    throw std::length_error("logical recovery baseline size overflow");
                }
                bytes += entry_bytes;
            }
            for (std::size_t i = 0u; i < baseline.delivery_markers.size(); ++i) {
                const std::uint64_t entry_bytes =
                    logical_recovery_marker_bytes(baseline.delivery_markers[i]);
                if (bytes > (std::numeric_limits<std::uint64_t>::max)() -
                        entry_bytes) {
                    throw std::length_error("logical recovery baseline size overflow");
                }
                bytes += entry_bytes;
            }
            for (std::size_t i = 0u;
                 i < baseline.delivery_watermarks.size(); ++i) {
                const std::uint64_t entry_bytes = logical_recovery_watermark_bytes(
                    baseline.delivery_watermarks[i]);
                if (bytes > (std::numeric_limits<std::uint64_t>::max)() -
                        entry_bytes) {
                    throw std::length_error("logical recovery baseline size overflow");
                }
                bytes += entry_bytes;
            }
            for (std::size_t i = 0u; i < baseline.delivery_order.size(); ++i) {
                const std::uint64_t entry_bytes = logical_recovery_order_bytes(
                    baseline.delivery_order[i]);
                if (bytes > (std::numeric_limits<std::uint64_t>::max)() -
                        entry_bytes) {
                    throw std::length_error("logical recovery baseline size overflow");
                }
                bytes += entry_bytes;
            }
            for (std::size_t i = 0u;
                 i < baseline.source_outbox_pending.size(); ++i) {
                const std::uint64_t entry_bytes = logical_recovery_outbox_bytes(
                    baseline.source_outbox_pending[i]);
                if (bytes > (std::numeric_limits<std::uint64_t>::max)() -
                        entry_bytes) {
                    throw std::length_error("logical recovery baseline size overflow");
                }
                bytes += entry_bytes;
            }
            return bytes;
        }

        static bool logical_schema_record_matches_adapter(
                const LogicalSchemaRegistryEntry& entry,
                const ILogicalTableAdapter& adapter) {
            const LogicalSchemaRef ref = adapter.schema_ref();
            if (!is_logical_schema_ref_complete(ref) ||
                ref.schema_id != entry.schema_id ||
                ref.kind != entry.record.kind ||
                ref.schema_version != entry.record.schema_version ||
                entry.record.dbi_name != adapter.primary_dbi()) {
                return false;
            }
            std::vector<std::string> adapter_dbis;
            std::vector<std::string> record_dbis;
            return canonical_logical_dbi_names(adapter.affected_dbis(),
                                               adapter_dbis) &&
                canonical_logical_dbi_names(entry.record.dbi_names,
                                            record_dbis) &&
                adapter_dbis == record_dbis;
        }

        void validate_logical_recovery_baseline(
                const FullSnapshotImportSession& session,
                const LogicalRecoveryBaseline& baseline) const {
            if (compare_node_id(baseline.source_node_id,
                                session.source_node_id) != 0 ||
                compare_node_id(baseline.source_db_uuid,
                                session.source_db_uuid) != 0 ||
                baseline.snapshot_id != session.snapshot_id) {
                throw std::invalid_argument(
                    "logical recovery baseline does not match snapshot identity");
            }
            std::map<std::string, bool> seen_schemas;
            for (std::size_t i = 0u; i < baseline.schemas.size(); ++i) {
                const LogicalSchemaRegistryEntry& entry = baseline.schemas[i];
                if (entry.schema_id.empty() ||
                    !seen_schemas.insert(std::make_pair(entry.schema_id, true)).second) {
                    throw std::invalid_argument(
                        "logical recovery baseline has duplicate or empty schema id");
                }
                ILogicalTableAdapter* adapter =
                    m_logical_registry.find(entry.schema_id);
                if (adapter == nullptr ||
                    !logical_schema_record_matches_adapter(entry, *adapter)) {
                    throw std::logic_error(
                        "logical recovery destination adapter does not match baseline");
                }
            }
            for (std::size_t i = 0u; i < baseline.delivery_markers.size(); ++i) {
                const LogicalDeliveryMarkerInfo& marker =
                    baseline.delivery_markers[i];
                if (compare_node_id(marker.destination_db_uuid,
                                    session.source_db_uuid) != 0) {
                    throw std::invalid_argument(
                        "logical recovery marker destination does not match snapshot db_uuid");
                }
            }
            for (std::size_t i = 0u; i < baseline.delivery_order.size(); ++i) {
                if (compare_node_id(baseline.delivery_order[i].origin_node_id,
                                    session.source_node_id) == 0) {
                    throw std::invalid_argument(
                        "logical recovery baseline contains a source self frontier");
                }
            }
            std::uint64_t previous_pending = 0u;
            for (std::size_t i = 0u;
                 i < baseline.source_outbox_pending.size(); ++i) {
                const LogicalDeliveryEnvelope& envelope =
                    baseline.source_outbox_pending[i];
                validate_logical_delivery_envelope(envelope);
                if (compare_node_id(envelope.destination_db_uuid,
                                    session.source_db_uuid) != 0 ||
                    compare_node_id(envelope.origin_node_id,
                                    session.source_node_id) != 0 ||
                    envelope.origin_sequence >
                        baseline.source_outbox_known_tail ||
                    (previous_pending != 0u && envelope.origin_sequence !=
                        previous_pending + 1u)) {
                    throw std::invalid_argument(
                        "logical recovery source outbox baseline is invalid");
                }
                previous_pending = envelope.origin_sequence;
            }
            if (!baseline.source_outbox_pending.empty() &&
                previous_pending != baseline.source_outbox_known_tail) {
                throw std::invalid_argument(
                    "logical recovery pending outbox does not reach known tail");
            }
        }

        void validate_logical_recovery_import_bounds(
                const FullSnapshotImportSession& session,
                const LogicalRecoveryBaseline& baseline) const {
            const std::uint64_t baseline_entries =
                logical_recovery_baseline_entry_count(baseline);
            const std::uint64_t baseline_bytes =
                logical_recovery_baseline_bytes(baseline);
            const std::uint64_t staged_operations =
                static_cast<std::uint64_t>(session.operations.size());
            const std::uint64_t max_operations =
                m_full_snapshot_import_options.max_staged_operations;
            const std::uint64_t max_bytes =
                m_full_snapshot_import_options.max_staged_bytes;
            if (staged_operations > max_operations ||
                session.staged_bytes > max_bytes ||
                baseline_entries > max_operations - staged_operations ||
                baseline_bytes > max_bytes - session.staged_bytes) {
                throw std::length_error(
                    "logical recovery import exceeds staged materialization budget");
            }
        }

        void apply_logical_recovery_baseline(
                MDBX_txn* txn,
                const FullSnapshotImportSession& session,
                const LogicalRecoveryBaseline& baseline) {
            SchemaRegistryStore schemas(m_conn->env_handle());
            LogicalDeliveryStore delivery(m_conn->env_handle());
            LogicalDeliveryOrderStore order(m_conn->env_handle());
            for (std::size_t i = 0u; i < baseline.schemas.size(); ++i) {
                const LogicalSchemaRegistryEntry& entry = baseline.schemas[i];
                ILogicalTableAdapter* adapter =
                    m_logical_registry.find(entry.schema_id);
                adapter->verify_storage(txn);
                schemas.register_or_verify(txn, entry.schema_id, entry.record);
            }
            for (std::size_t i = 0u; i < baseline.delivery_markers.size(); ++i) {
                delivery.restore_marker(txn, baseline.delivery_markers[i]);
            }
            for (std::size_t i = 0u; i < baseline.delivery_watermarks.size(); ++i) {
                delivery.restore_watermark(txn,
                                           baseline.delivery_watermarks[i]);
            }
            for (std::size_t i = 0u;
                 i < baseline.source_outbox_pending.size(); ++i) {
                if (!delivery.try_mark_applied(
                        txn, baseline.source_outbox_pending[i])) {
                    throw std::runtime_error(
                        "logical recovery source outbox marker conflicts");
                }
            }
            for (std::size_t i = 0u; i < baseline.delivery_order.size(); ++i) {
                order.restore_entry(txn, baseline.delivery_order[i]);
            }
            if (baseline.source_outbox_known_tail != 0u) {
                LogicalDeliveryOrderEntry source_frontier;
                source_frontier.origin_node_id = session.source_node_id;
                source_frontier.acknowledged_through =
                    baseline.source_outbox_known_tail;
                order.restore_entry(txn, source_frontier);
            }
        }

        std::shared_ptr<FullSnapshotSession> materialize_full_snapshot(
                const FullSnapshotExportOptions& options,
                const NodeId& requester,
                bool logical_recovery,
                const std::string& snapshot_id,
                const CancellationToken* cancel_token) const {
            throw_if_cancelled(cancel_token);
            std::shared_ptr<FullSnapshotSession> session(
                new FullSnapshotSession());
            session->requester = requester;
            session->snapshot_id = snapshot_id;
            session->replacement_scope = options.replacement_scope;
            session->logical_recovery = logical_recovery;

            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            throw_if_cancelled(cancel_token);
            MetaStore meta(m_conn->env_handle());
            meta.open(txn.handle());
            session->source_node_id = meta.get_node_id(txn.handle());
            session->source_db_uuid = meta.get_db_uuid(txn.handle());
            if (compare_node_id(session->source_node_id, NodeId()) == 0 ||
                compare_node_id(session->source_db_uuid, NodeId()) == 0) {
                throw std::logic_error(
                    "full snapshot source identity is not initialized");
            }

            if (!logical_recovery && options.replacement_scope ==
                FullSnapshotScope::CompleteUserDatabase) {
                require_raw_only_complete_snapshot_source(txn.handle());
            }

            session->manifest = options.replacement_scope ==
                    FullSnapshotScope::CompleteUserDatabase
                ? enumerate_user_snapshot_manifest(txn.handle())
                : options.manifest;
            reject_versioned_full_snapshot_manifest(
                txn.handle(), session->manifest);
            if (session->replacement_scope ==
                    FullSnapshotScope::CompleteUserDatabase &&
                session->manifest.empty()) {
                throw std::runtime_error(
                    "complete full snapshot source has no user DBIs");
            }

            throw_if_cancelled(cancel_token);

            if (options.replacement_scope ==
                    FullSnapshotScope::CompleteUserDatabase) {
                const MDBX_dbi changelog_dbi = open_changelog_ro(txn.handle());
                session->source_tail = read_applied_cursor(
                    txn.handle(), SyncCursor());
                merge_sync_cursor_max(session->source_tail,
                                      collect_known_tail(txn.handle(), changelog_dbi, true));
            }

            MaterializationBudget materialization_budget(options);
            if (logical_recovery) {
#if defined(MDBXC_TEST_LOGICAL_RECOVERY_MATERIALIZATION_CHECKPOINT)
                if (m_logical_recovery_materialization_checkpoint) {
                    m_logical_recovery_materialization_checkpoint();
                }
#endif
                collect_logical_recovery_baseline(
                    txn.handle(), *session, materialization_budget, cancel_token);
            }
            for (std::size_t i = 0u; i < session->manifest.size(); ++i) {
                throw_if_cancelled(cancel_token);
                const FullSnapshotManifestEntry& entry = session->manifest[i];
                const auto existing = dbi_detail::lookup_named_dbi(txn.handle(), entry.dbi_name);
                if (!existing.found) {
                    throw std::runtime_error(
                        "full snapshot manifest DBI does not exist: " +
                        entry.dbi_name);
                }
                const std::uint32_t actual_flags = persistent_dbi_flags(
                    static_cast<std::uint32_t>(existing.flags));
                if (actual_flags != entry.dbi_flags) {
                    throw std::runtime_error(
                        "full snapshot manifest DBI flags mismatch: " +
                        entry.dbi_name);
                }
                MDBX_dbi dbi = 0;
                int rc = m_conn->open_sync_user_dbi(txn.handle(), entry.dbi_name, existing.flags, dbi);
                check_mdbx(rc, "full snapshot failed to open DBI '" + entry.dbi_name + "'");

                append_full_snapshot_operation(*session, materialization_budget,
                    entry.dbi_name, actual_flags, ChangeOpType::ClearTable,
                    nullptr, nullptr);

                MDBX_cursor* raw = nullptr;
                check_mdbx(mdbx_cursor_open(txn.handle(), dbi, &raw),
                           "full snapshot failed to open DBI cursor");
                CursorGuard cursor(raw);
                MDBX_val key;
                MDBX_val value;
                rc = mdbx_cursor_get(raw, &key, &value, MDBX_FIRST);
                while (rc == MDBX_SUCCESS) {
                    throw_if_cancelled(cancel_token);
                    append_full_snapshot_operation(*session, materialization_budget,
                        entry.dbi_name, actual_flags, ChangeOpType::Put,
                        &key, &value);
                    rc = mdbx_cursor_get(raw, &key, &value, MDBX_NEXT);
                }
                if (rc != MDBX_NOTFOUND) {
                    check_mdbx(rc, "full snapshot failed to scan DBI '" +
                               entry.dbi_name + "'");
                }
            }
            return session;
        }

        // Probe only sizes, never a growing copy of the page or a live
        // continuation. A short last operation can cost less than the token
        // it removes. Stop only when even the token-free page cannot fit.
        static PullResponse make_full_snapshot_page(
                FullSnapshotSession& session,
                const PullRequest& request,
                std::size_t start_operation,
                std::uint64_t chunk_index,
                LogicalRecoveryBaseline* final_baseline) {
            const CodecBounds bounds;
            const std::uint64_t hard_limit = (std::min<std::uint64_t>)(
                request.max_single_batch_bytes, bounds.max_snapshot_chunk_bytes);
            const std::uint64_t soft_limit = request.max_bytes;
            PullResponse out;
            FullSnapshotChunk& chunk = out.snapshot_chunk;
            chunk.source_node_id = session.source_node_id;
            chunk.source_db_uuid = session.source_db_uuid;
            chunk.snapshot_id = session.snapshot_id;
            chunk.source_tail = session.source_tail;
            chunk.chunk_index = chunk_index;
            chunk.replacement_scope = session.replacement_scope;
            chunk.manifest = session.manifest;
            chunk.batch.origin_node_id = session.source_node_id;

            const std::uint64_t header_bytes =
                FullSnapshotCodec::header_bytes(chunk, bounds);
            std::uint64_t batch_bytes = ChangeBatchCodec::encode(chunk.batch, &bounds).size();
            const std::string prefix = session.snapshot_id + ":" +
                std::to_string(chunk_index + 1u) + ":";
            std::size_t end = start_operation;
            std::uint64_t chosen_bytes = 0u;
            for (std::size_t i = start_operation;
                 i < session.operations.size() &&
                 i - start_operation < bounds.max_ops_per_batch; ++i) {
                batch_bytes += FullSnapshotCodec::operation_bytes(session.operations[i]);
                if (batch_bytes > bounds.max_batch_total_bytes) break;
                const std::uint64_t minimum = header_bytes + batch_bytes;
                // The first whole operation can exceed the soft budget.
                const bool enforce_soft = end != start_operation && soft_limit != 0u;
                if (minimum > hard_limit || (enforce_soft && minimum > soft_limit)) break;
                const std::uint64_t candidate = minimum + (i + 1u < session.operations.size()
                    ? prefix.size() + std::to_string(i + 1u).size() : 0u);
                if (candidate <= hard_limit && (!enforce_soft || candidate <= soft_limit)) {
                    end = i + 1u;
                    chosen_bytes = candidate;
                }
            }
            if (end == start_operation) {
                throw std::length_error(
                    "full snapshot operation exceeds max_single_batch_bytes or codec bounds");
            }

            chunk.batch.ops.assign(session.operations.begin() + start_operation,
                                   session.operations.begin() + end);
            chunk.has_more = end < session.operations.size();
            if (chunk.has_more) {
                chunk.continuation = prefix + std::to_string(end);
                chunk.batch.batch_flags = BATCH_HAS_MORE;
            }
            if (FullSnapshotCodec::encode(chunk, &bounds).size() != chosen_bytes) {
                throw std::logic_error("full snapshot page wire size mismatch");
            }
            out.ok = true;
            out.is_full_snapshot = true;
            out.has_more = chunk.has_more;
            out.remote_tail = session.source_tail;
            out.remote_tail_known = true;
            if (session.logical_recovery && !out.has_more && final_baseline != nullptr) {
                *final_baseline = session.logical_recovery_baseline;
            }
            if (chunk.has_more) {
                FullSnapshotContinuation continuation;
                continuation.next_operation = end;
                continuation.chunk_index = chunk_index + 1u;
                session.continuations.emplace(chunk.continuation, continuation);
            }
            return out;
        }

        PullResponse handle_full_snapshot_pull(
                const PullRequest& request,
                SnapshotStart& start,
                bool logical_recovery = false,
                LogicalRecoveryBaseline* final_baseline = nullptr,
                const CancellationToken* cancel_token = nullptr) {
            PullResponse out;
            if (cancel_token != nullptr &&
                cancel_token->is_cancellation_requested()) {
                out.ok = false;
                out.error = "full snapshot materialization cancelled";
                out.error_retryable = true;
                return out;
            }
            if (request.full_snapshot_id.empty() !=
                request.full_snapshot_continuation.empty()) {
                out.ok = false;
                out.error =
                    "full snapshot session id and continuation must both be empty or set";
                out.error_code = SyncResponseErrorCode::SnapshotSessionInvalid;
                return out;
            }
            if (!request.have.last_seq_by_origin.empty()) {
                out.ok = false;
                out.error = "full snapshot requires an empty receiver cursor";
                out.error_code = SyncResponseErrorCode::SnapshotSessionInvalid;
                return out;
            }

            std::shared_ptr<FullSnapshotSession> session;
            if (request.full_snapshot_id.empty()) {
                FullSnapshotExportOptions options;
                PullResponse first_page;
                {
                    std::lock_guard<std::mutex> lock(m_full_snapshot_mutex);
                    prune_expired_full_snapshot_sessions_locked();
                    options = m_full_snapshot_options;
                    if (!full_snapshot_export_is_configured(options)) {
                        out.ok = false;
                        out.error = "full snapshot source export is not configured";
                        out.error_code =
                            SyncResponseErrorCode::SnapshotNotConfigured;
                        return out;
                    }
                    if (logical_recovery && options.replacement_scope !=
                            FullSnapshotScope::CompleteUserDatabase) {
                        out.ok = false;
                        out.error =
                            "logical recovery requires CompleteUserDatabase snapshot export";
                        out.error_code =
                            SyncResponseErrorCode::SnapshotNotConfigured;
                        return out;
                    }
                    if (m_full_snapshot_sessions.size() +
                        m_full_snapshot_creating >= options.max_active_sessions) {
                        out.ok = false;
                        out.error = "full snapshot session capacity is exhausted";
                        out.error_code = SyncResponseErrorCode::SnapshotSessionBusy;
                        out.error_retryable = true;
                        return out;
                    }
                    start.reserve_locked();
                }
                try {
                    session = materialize_full_snapshot(
                        options, request.requester, logical_recovery, make_full_snapshot_id(),
                        cancel_token);
                    throw_if_cancelled(cancel_token);
                    // Keep the reservation until page zero is ready. A rejected
                    // start returns no ID with which to resume this session.
                    first_page = make_full_snapshot_page(
                        *session, request, 0u, 0u, final_baseline);
                    throw_if_cancelled(cancel_token);
                } catch (const mdbxc::detail::OsRandomError& e) {
                    out.ok = false;
                    out.error = e.what();
                    return out;
                } catch (const FullSnapshotCancelled& e) {
                    out.ok = false;
                    out.error = e.what();
                    out.error_retryable = true;
                    return out;
                } catch (const FullSnapshotLogicalStateUnsupported& e) {
                    out.ok = false;
                    out.error = e.what();
                    out.error_code =
                        SyncResponseErrorCode::SnapshotLogicalStateUnsupported;
                    return out;
                } catch (const FullSnapshotVersionedDbiUnsupported& e) {
                    out.ok = false;
                    out.error = e.what();
                    out.error_code = SyncResponseErrorCode::UnsupportedFullSnapshot;
                    return out;
                } catch (const std::length_error& e) {
                    out.ok = false;
                    out.error = e.what();
                    out.error_code = SyncResponseErrorCode::BatchTooLarge;
                    return out;
                }
                {
                    std::lock_guard<std::mutex> lock(m_full_snapshot_mutex);
                    prune_expired_full_snapshot_sessions_locked();
                    if (!start.publish_locked(session, first_page.has_more)) {
                        out.ok = false;
                        out.error = "full snapshot session id collided with an active session";
                        out.error_code = SyncResponseErrorCode::SnapshotSessionBusy;
                        out.error_retryable = true;
                        return out;
                    }
                }
                return first_page;
            }

            {
                std::lock_guard<std::mutex> lock(m_full_snapshot_mutex);
                prune_expired_full_snapshot_sessions_locked();
                std::map<std::string,
                         std::shared_ptr<FullSnapshotSession>>::const_iterator it =
                    m_full_snapshot_sessions.find(request.full_snapshot_id);
                if (it == m_full_snapshot_sessions.end() || !it->second->issued) {
                    out.ok = false;
                    out.error = "full snapshot session is unknown or expired";
                    out.error_code = SyncResponseErrorCode::SnapshotSessionInvalid;
                    return out;
                }
                session = it->second;
                if (session->logical_recovery != logical_recovery) {
                    out.ok = false;
                    out.error = "full snapshot session belongs to another protocol";
                    out.error_code = SyncResponseErrorCode::SnapshotSessionInvalid;
                    return out;
                }
            }

            std::lock_guard<std::mutex> lock(session->mutex);
            if (compare_node_id(session->requester, request.requester) != 0) {
                out.ok = false;
                out.error = "full snapshot requester does not own this session";
                out.error_code = SyncResponseErrorCode::SnapshotSessionInvalid;
                return out;
            }
            const auto continuation =
                session->continuations.find(request.full_snapshot_continuation);
            if (continuation == session->continuations.end()) {
                out.ok = false;
                out.error = "full snapshot continuation is invalid";
                out.error_code = SyncResponseErrorCode::SnapshotSessionInvalid;
                return out;
            }
            {
                std::lock_guard<std::mutex> sessions_lock(
                    m_full_snapshot_mutex);
                std::map<std::string,
                         std::shared_ptr<FullSnapshotSession>>::const_iterator it =
                    m_full_snapshot_sessions.find(session->snapshot_id);
                if (it == m_full_snapshot_sessions.end() ||
                    it->second != session) {
                    out.ok = false;
                    out.error = "full snapshot session is unknown or expired";
                    out.error_code = SyncResponseErrorCode::SnapshotSessionInvalid;
                    return out;
                }
                session->last_access = std::chrono::steady_clock::now();
            }
            try {
                return make_full_snapshot_page(
                    *session, request, continuation->second.next_operation,
                    continuation->second.chunk_index, final_baseline);
            } catch (const std::length_error& e) {
                out.ok = false;
                out.error = e.what();
                out.error_code = SyncResponseErrorCode::BatchTooLarge;
                return out;
            }
        }

        static bool full_snapshot_metadata_matches(
                const FullSnapshotImportSession& session,
                const FullSnapshotChunk& chunk) {
            return compare_node_id(session.source_node_id,
                                   chunk.source_node_id) == 0 &&
                compare_node_id(session.source_db_uuid,
                                chunk.source_db_uuid) == 0 &&
                session.snapshot_id == chunk.snapshot_id &&
                session.source_tail.last_seq_by_origin ==
                    chunk.source_tail.last_seq_by_origin &&
                session.replacement_scope == chunk.replacement_scope &&
                session.manifest_version == chunk.manifest_version &&
                full_snapshot_manifest_equal(session.manifest, chunk.manifest);
        }

        std::unique_ptr<FullSnapshotImportSession>
        make_full_snapshot_import_session(const FullSnapshotChunk& chunk,
                                          bool logical_recovery) const {
            std::unique_ptr<FullSnapshotImportSession> session(
                new FullSnapshotImportSession());
            session->source_node_id = chunk.source_node_id;
            session->source_db_uuid = chunk.source_db_uuid;
            session->snapshot_id = chunk.snapshot_id;
            session->source_tail = chunk.source_tail;
            session->replacement_scope = chunk.replacement_scope;
            session->manifest_version = chunk.manifest_version;
            session->manifest = chunk.manifest;
            session->logical_recovery = logical_recovery;
            for (std::size_t i = 0u; i < session->manifest.size(); ++i) {
                session->replacement_state[session->manifest[i].dbi_name] =
                    FullSnapshotImportSession::ReplacementState::NotSeen;
            }
            return session;
        }

        void restore_persisted_full_snapshot_import_locked() {
            if (m_full_snapshot_import_session ||
                !m_full_snapshot_import_options.persist_complete_staging) {
                return;
            }
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            FullSnapshotImportStore staged(m_conn->env_handle());
            std::unique_ptr<FullSnapshotImportSession> restored;
            const bool found = staged.for_each(
                txn.handle(),
                [this, &restored](const FullSnapshotChunk& chunk) {
                    if (!restored) {
                        if (chunk.replacement_scope !=
                            FullSnapshotScope::CompleteUserDatabase) {
                            throw std::runtime_error(
                                "persisted snapshot import is not CompleteUserDatabase");
                        }
                        restored = make_full_snapshot_import_session(chunk, false);
                    }
                    FullSnapshotImportSession& session = *restored;
                    if (!full_snapshot_metadata_matches(session, chunk) ||
                        chunk.chunk_index != session.next_chunk_index) {
                        throw std::runtime_error(
                            "persisted snapshot import metadata does not match");
                    }
                    append_full_snapshot_import_chunk(session, chunk);
                    ++session.next_chunk_index;
                    session.continuation = chunk.continuation;
                });
            if (found) {
                m_full_snapshot_import_session = std::move(restored);
            }
        }

        void persist_full_snapshot_import_chunk_locked(
                const FullSnapshotImportSession& session,
                const FullSnapshotChunk& chunk) {
            if (!m_full_snapshot_import_options.persist_complete_staging ||
                session.logical_recovery ||
                session.replacement_scope !=
                    FullSnapshotScope::CompleteUserDatabase) {
                return;
            }
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            FullSnapshotImportStore staged(m_conn->env_handle());
            staged.append(txn.handle(), chunk);
            txn.commit();
        }

        void discard_persisted_full_snapshot_import_locked() {
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            FullSnapshotImportStore staged(m_conn->env_handle());
            staged.discard(txn.handle());
            txn.commit();
        }

        void append_full_snapshot_import_chunk(
                FullSnapshotImportSession& session,
                const FullSnapshotChunk& chunk) const {
            std::map<std::string, FullSnapshotImportSession::ReplacementState>
                replacement_state = session.replacement_state;
            for (std::size_t i = 0u; i < chunk.batch.ops.size(); ++i) {
                const ChangeOp& op = chunk.batch.ops[i];
                std::map<std::string,
                         FullSnapshotImportSession::ReplacementState>::iterator
                    state = replacement_state.find(op.dbi_name);
                if (state == replacement_state.end()) {
                    throw std::invalid_argument(
                        "full snapshot operation is outside the replacement plan");
                }
                if (op.op_type == ChangeOpType::ClearTable) {
                    if (state->second !=
                        FullSnapshotImportSession::ReplacementState::NotSeen) {
                        throw std::invalid_argument(
                            "full snapshot replacement DBI was cleared twice");
                    }
                    state->second =
                        FullSnapshotImportSession::ReplacementState::Cleared;
                } else if (op.op_type == ChangeOpType::Put) {
                    if (state->second ==
                        FullSnapshotImportSession::ReplacementState::NotSeen) {
                        throw std::invalid_argument(
                            "full snapshot Put precedes its replacement clear");
                    }
                    state->second =
                        FullSnapshotImportSession::ReplacementState::ReceivingPuts;
                } else {
                    throw std::invalid_argument(
                        "full snapshot replacement operation is unsupported");
                }
            }
            const std::uint64_t operation_count =
                static_cast<std::uint64_t>(session.operations.size());
            const std::uint64_t incoming_count =
                static_cast<std::uint64_t>(chunk.batch.ops.size());
            if (operation_count >
                    m_full_snapshot_import_options.max_staged_operations ||
                incoming_count >
                    m_full_snapshot_import_options.max_staged_operations -
                        operation_count) {
                throw std::length_error(
                    "full snapshot import exceeds max_staged_operations");
            }

            std::uint64_t additional_bytes = 0u;
            for (std::size_t i = 0u; i < chunk.batch.ops.size(); ++i) {
                const std::uint64_t operation_bytes =
                    full_snapshot_operation_bytes(chunk.batch.ops[i]);
                if (operation_bytes >
                        m_full_snapshot_import_options.max_staged_bytes -
                            session.staged_bytes - additional_bytes) {
                    throw std::length_error(
                        "full snapshot import exceeds max_staged_bytes");
                }
                additional_bytes += operation_bytes;
            }
            session.operations.insert(session.operations.end(),
                                      chunk.batch.ops.begin(),
                                      chunk.batch.ops.end());
            session.staged_bytes += additional_bytes;
            session.replacement_state.swap(replacement_state);
        }

        static void require_complete_full_snapshot_replacement_plan(
                const FullSnapshotImportSession& session) {
            for (std::map<std::string,
                          FullSnapshotImportSession::ReplacementState>::const_iterator
                    it = session.replacement_state.begin();
                 it != session.replacement_state.end(); ++it) {
                if (it->second ==
                    FullSnapshotImportSession::ReplacementState::NotSeen) {
                    throw std::invalid_argument(
                        "full snapshot replacement plan omits manifest DBI: " +
                        it->first);
                }
            }
        }

        static bool full_snapshot_manifest_flags(
                const std::vector<FullSnapshotManifestEntry>& manifest,
                const std::string& name,
                std::uint32_t& flags) {
            for (std::size_t i = 0u; i < manifest.size(); ++i) {
                if (manifest[i].dbi_name == name) {
                    flags = manifest[i].dbi_flags;
                    return true;
                }
            }
            return false;
        }

        void require_fresh_full_snapshot_target(
                MDBX_txn* txn,
                MetaStore& meta,
                const FullSnapshotImportSession& session) const {
            if (compare_node_id(meta.get_db_uuid(txn),
                                session.source_db_uuid) != 0) {
                throw std::invalid_argument(
                    "full snapshot source db_uuid does not match destination");
            }
            const NodeId local_node_id = meta.get_node_id(txn);
            if (is_zero_sync_id(local_node_id)) {
                throw std::logic_error(
                    "full snapshot destination node identity is not initialized");
            }
            if (compare_node_id(local_node_id, session.source_node_id) == 0) {
                throw std::logic_error(
                    "full snapshot source and destination node identities match");
            }
            if (session.replacement_scope ==
                    FullSnapshotScope::CompleteUserDatabase &&
                session.source_tail.last_seq_for(local_node_id) != 0u) {
                throw std::logic_error(
                    "full snapshot destination node identity appears in source tail");
            }
            reject_versioned_full_snapshot_manifest(txn, session.manifest);
            if (has_persistent_logical_state(txn)) {
                throw std::logic_error(
                    "full snapshot destination has persistent logical state");
            }
            if (!meta.changelog_floors(txn).empty() ||
                existing_user_dbi_has_entries(txn, "_mdbxc_changelog") ||
                existing_user_dbi_has_entries(txn, "_mdbxc_origins")) {
                throw std::logic_error(
                    "full snapshot destination has local changelog history");
            }
            if (existing_user_dbi_has_entries(txn, "_mdbxc_applied")) {
                throw std::logic_error(
                    "full snapshot destination has an applied cursor");
            }
            MDBX_val marker;
            if (meta.read_raw_baseline(txn, marker) ||
                existing_user_dbi_has_entries(txn, "_mdbxc_receiver_mode") ||
                existing_user_dbi_has_entries(txn, "_mdbxc_selective_progress")) {
                throw std::logic_error(
                    "full snapshot destination already accepted replication");
            }

            if (session.replacement_scope ==
                    FullSnapshotScope::CompleteUserDatabase) {
                const std::vector<FullSnapshotManifestEntry> destination =
                    enumerate_user_snapshot_manifest(txn);
                for (std::size_t i = 0u; i < destination.size(); ++i) {
                    std::uint32_t manifest_flags = 0u;
                    if (!full_snapshot_manifest_flags(
                            session.manifest, destination[i].dbi_name,
                            manifest_flags) ||
                        manifest_flags != destination[i].dbi_flags) {
                        throw std::logic_error(
                            "complete full snapshot destination has a user DBI "
                            "outside the source manifest: " +
                            destination[i].dbi_name);
                    }
                }
            }

            for (std::size_t i = 0u; i < session.manifest.size(); ++i) {
                const FullSnapshotManifestEntry& entry = session.manifest[i];
                MDBX_dbi dbi = 0;
                int error_code = MDBX_SUCCESS;
                if (!open_existing_user_dbi(txn, entry.dbi_name,
                                            entry.dbi_flags, dbi,
                                            error_code)) {
                    throw std::runtime_error(
                        "full snapshot destination DBI flags mismatch: " +
                        entry.dbi_name);
                }
                if (dbi == 0) continue;

                unsigned actual_raw = 0u;
                check_mdbx(mdbx_dbi_flags(txn, dbi, &actual_raw),
                           "full snapshot failed to read destination DBI flags");
                if (persistent_dbi_flags(static_cast<std::uint32_t>(actual_raw)) !=
                    entry.dbi_flags) {
                    throw std::runtime_error(
                        "full snapshot destination DBI flags mismatch: " +
                        entry.dbi_name);
                }
                MDBX_stat stat;
                check_mdbx(mdbx_dbi_stat(txn, dbi, &stat, sizeof(stat)),
                           "full snapshot failed to inspect destination DBI");
                if (stat.ms_entries != 0u) {
                    throw std::logic_error(
                        "full snapshot destination DBI is not empty: " +
                        entry.dbi_name);
                }
            }
        }

        FullSnapshotImportResult apply_full_snapshot_chunk_locked(
                const FullSnapshotChunk& chunk,
                const LogicalRecoveryBaseline* logical_baseline,
                bool logical_recovery,
                Connection::SyncApplyNotification& notification,
                bool& notification_ready,
                bool record_baseline = false) {
            bool starting_nonpersistent_complete_import = false;
            if (chunk.replacement_scope != FullSnapshotScope::ManifestOnly &&
                chunk.replacement_scope !=
                    FullSnapshotScope::CompleteUserDatabase) {
                throw std::invalid_argument(
                    "full snapshot importer received an unsupported replacement scope");
            }
            if (!logical_recovery &&
                m_full_snapshot_import_options.persist_complete_staging) {
                restore_persisted_full_snapshot_import_locked();
            }
            if (!m_full_snapshot_import_session) {
                if (chunk.chunk_index != 0u) {
                    throw std::invalid_argument(
                        "full snapshot import must begin at chunk zero");
                }
                starting_nonpersistent_complete_import =
                    !logical_recovery &&
                    chunk.replacement_scope ==
                        FullSnapshotScope::CompleteUserDatabase &&
                    !m_full_snapshot_import_options.persist_complete_staging;
                auto session = make_full_snapshot_import_session(chunk, logical_recovery);
                // Avoid staging a known-incompatible image. This is only an
                // early check: the final writer must repeat it before any put.
                auto read = m_conn->transaction(TransactionMode::READ_ONLY);
                MetaStore meta(m_conn->env_handle());
                meta.open(read.handle());
                require_fresh_full_snapshot_target(read.handle(), meta, *session);
                m_full_snapshot_import_session = std::move(session);
            }

            FullSnapshotImportSession& session =
                *m_full_snapshot_import_session;
            if (chunk.chunk_index != session.next_chunk_index ||
                !full_snapshot_metadata_matches(session, chunk) ||
                session.logical_recovery != logical_recovery) {
                throw std::invalid_argument(
                    "full snapshot chunk does not match the active import session");
            }
            if ((!logical_recovery && logical_baseline != nullptr) ||
                (logical_recovery &&
                 (chunk.has_more ? logical_baseline != nullptr :
                                   logical_baseline == nullptr))) {
                throw std::invalid_argument(
                    "logical recovery baseline does not match snapshot finality");
            }
            append_full_snapshot_import_chunk(session, chunk);
            ++session.next_chunk_index;
            session.continuation = chunk.continuation;
            if (starting_nonpersistent_complete_import) {
                discard_persisted_full_snapshot_import_locked();
            }

            FullSnapshotImportResult result;
            result.next_chunk_index = session.next_chunk_index;
            if (chunk.has_more) {
                persist_full_snapshot_import_chunk_locked(session, chunk);
                return result;
            }

            require_complete_full_snapshot_replacement_plan(session);

            {
                const Connection::SyncApplyWriteGuard sync_apply_guard =
                    m_conn->sync_apply_write_guard();
                auto txn = m_conn->transaction(TransactionMode::WRITABLE);
                MetaStore meta(m_conn->env_handle());
                meta.open(txn.handle());
                require_fresh_full_snapshot_target(txn.handle(), meta, session);
                if (session.replacement_scope ==
                        FullSnapshotScope::CompleteUserDatabase) {
                    ReceiverReplicationModeStore receiver_mode(
                        m_conn->env_handle());
                    receiver_mode.open(txn.handle());
                    if (!receiver_mode.claim_full_global(
                            txn.handle(), meta.get_db_uuid(txn.handle()))) {
                        throw std::logic_error(
                            "selective receiver cannot import a complete raw snapshot");
                    }
                }
                if (logical_recovery) {
                    validate_logical_recovery_baseline(session,
                                                       *logical_baseline);
                    validate_logical_recovery_import_bounds(session,
                                                            *logical_baseline);
                }

                std::vector<std::string> affected_dbi_names;
                for (std::size_t i = 0u; i < session.manifest.size(); ++i) {
                    add_unique_dbi_name(affected_dbi_names,
                                        session.manifest[i].dbi_name);
                }
                const std::size_t applied_operations = session.operations.size();

                ApplyCache dbi_cache;
                for (std::size_t i = 0u; i < session.operations.size(); ++i) {
                    if (!apply_one_op(txn.handle(), session.operations[i], dbi_cache))
                        throw std::runtime_error("Snapshot physical key mismatch");
                }

                if (session.replacement_scope ==
                        FullSnapshotScope::CompleteUserDatabase) {
                    AppliedStore applied(m_conn->env_handle());
                    applied.open(txn.handle());
                    for (std::map<NodeId, std::uint64_t>::const_iterator it =
                            session.source_tail.last_seq_by_origin.begin();
                         it != session.source_tail.last_seq_by_origin.end(); ++it) {
                        applied.set_last_applied_seq(txn.handle(), it->first,
                                                     it->second);
                    }
                }
                if (logical_recovery) {
                    apply_logical_recovery_baseline(txn.handle(), session,
                                                    *logical_baseline);
                }
                if (!logical_recovery &&
                    session.replacement_scope ==
                        FullSnapshotScope::CompleteUserDatabase) {
                    FullSnapshotImportStore staged(m_conn->env_handle());
                    staged.discard(txn.handle());
                    if (record_baseline) {
                        record_raw_baseline(txn.handle(), session.source_node_id);
                    }
                }
                txn.commit();
                result.completed = true;
                m_full_snapshot_import_session.reset();
                try {
                    notification = m_conn->mark_sync_apply_committed(
                        1u, applied_operations, affected_dbi_names);
                    notification_ready = true;
                } catch (...) {
                    // Native commit is durable; observer bookkeeping is best effort.
                }
            }
            return result;
        }

        NodeId read_db_uuid(MDBX_txn* txn) const {
            MetaStore meta(m_conn->env_handle());
            meta.open(txn);
            return meta.get_db_uuid(txn);
        }

        static PullResponse pull_db_id_mismatch() {
            PullResponse out;
            out.ok = false;
            out.error = "db_id mismatch";
            out.error_code = SyncResponseErrorCode::DbIdMismatch;
            return out;
        }

        /// \brief Returns true when \p request_db_id matches the local
        /// \c db_uuid. A zero \p request_db_id is rejected: callers must
        /// know the database identity before issuing pull/push requests.
        bool db_id_matches(const NodeId& request_db_id) const {
            const NodeId zero{};
            if (compare_node_id(request_db_id, zero) == 0) return false;
            return compare_node_id(request_db_id, db_uuid()) == 0;
        }

        static ChangeBatch make_raw_change_batch(
                const ScopedChangeBatch& scoped) {
            ChangeBatch raw;
            raw.version = scoped.version;
            raw.batch_flags = scoped.batch_flags;
            raw.origin_node_id = scoped.designated_writer_origin;
            raw.seq = scoped.scope_sequence;
            raw.time_unix_ns = scoped.time_unix_ns;
            raw.ops = scoped.ops;
            return raw;
        }

        static ScopedChangeBatch make_scoped_change_batch(
                const std::string& scope_id, const ChangeBatch& raw) {
            ScopedChangeBatch scoped;
            scoped.version = raw.version;
            scoped.batch_flags = raw.batch_flags;
            scoped.scope_id = scope_id;
            scoped.designated_writer_origin = raw.origin_node_id;
            scoped.scope_sequence = raw.seq;
            scoped.time_unix_ns = raw.time_unix_ns;
            scoped.ops = raw.ops;
            return scoped;
        }

        static const SelectiveReplicationDbi* find_scoped_manifest_dbi(
                const SelectiveReplicationDescriptor& descriptor,
                const std::string& dbi_name) {
            for (std::size_t i = 0u; i < descriptor.manifest.size(); ++i) {
                if (descriptor.manifest[i].dbi_name() == dbi_name) {
                    return &descriptor.manifest[i];
                }
            }
            return nullptr;
        }

        static bool validate_scoped_batch_for_descriptor(
                const ScopedChangeBatch& batch,
                const SelectiveReplicationDescriptor& descriptor,
                SelectiveReplicationErrorCode& error_code,
                std::string& error) {
            if (batch.scope_id != descriptor.scope_id) {
                error_code = SelectiveReplicationErrorCode::
                    ScopeDescriptorMismatch;
                error = "scoped batch scope does not match descriptor";
                return false;
            }
            if (compare_node_id(batch.designated_writer_origin,
                                descriptor.designated_writer_origin) != 0) {
                error_code = SelectiveReplicationErrorCode::
                    WrongDesignatedWriter;
                error = "scoped batch origin is not the designated writer";
                return false;
            }
            if (batch.version != 1u || batch.batch_flags != BATCH_NONE ||
                batch.scope_sequence == 0u || batch.ops.empty()) {
                error_code = SelectiveReplicationErrorCode::
                    ScopeDescriptorMismatch;
                error = "scoped batch header is invalid";
                return false;
            }
            for (std::size_t i = 0u; i < batch.ops.size(); ++i) {
                const SelectiveReplicationDbi* manifest_dbi =
                    find_scoped_manifest_dbi(
                        descriptor, batch.ops[i].dbi_name);
                if (manifest_dbi == nullptr ||
                    manifest_dbi->dbi_flags() != batch.ops[i].dbi_flags) {
                    error_code = SelectiveReplicationErrorCode::
                        OutOfScopeOperation;
                    error =
                        "scoped operation is outside the descriptor manifest";
                    return false;
                }
            }
            error_code = SelectiveReplicationErrorCode::None;
            error.clear();
            return true;
        }

        void validate_selective_descriptor_for_apply(
                MDBX_txn* txn,
                const SelectiveReplicationDescriptor& descriptor) const {
            for (std::size_t i = 0u; i < descriptor.manifest.size(); ++i) {
                const SelectiveReplicationDbi& dbi = descriptor.manifest[i];
                if (dbi.dbi_flags() != persistent_dbi_flags(dbi.dbi_flags())) {
                    throw std::invalid_argument(
                        "selective descriptor has unsupported DBI flags");
                }
                if (m_conn->is_sync_versioned_dbi(txn, dbi.dbi_name()) ||
                    m_conn->is_sync_logical_dbi(txn, dbi.dbi_name())) {
                    throw std::logic_error(
                        "selective DBI is already owned by another sync authority");
                }
                std::uint32_t actual_flags = 0u;
                if (read_existing_user_dbi_flags(
                        txn, dbi.dbi_name(), actual_flags) &&
                    actual_flags != dbi.dbi_flags()) {
                    throw std::logic_error(
                        "selective descriptor DBI flags mismatch");
                }
            }
        }

        void initialize_system_stores(MDBX_txn* txn) {
            txn = checked_external_txn(txn, "SyncEngine::initialize_system_stores");
            MetaStore meta(m_conn->env_handle());
            ChangeLogStore change_log(m_conn->env_handle());
            AppliedStore applied(m_conn->env_handle());
            SchemaRegistryStore schemas(m_conn->env_handle());
            LogicalDeliveryStore logical_delivery(m_conn->env_handle());
            LogicalDeliveryOrderStore logical_delivery_order(m_conn->env_handle());
            LogicalOutboxStore logical_outbox(m_conn->env_handle());
            meta.open(txn);
            change_log.open(txn);
            applied.open(txn);
            schemas.open(txn);
            logical_delivery.open(txn);
            logical_delivery_order.open(txn);
            logical_outbox.open(txn);
        }

        static ApplyOutcome make_apply_outcome(ApplyResult result,
                                               const ChangeBatch& batch,
                                               std::uint64_t last_applied_seq) {
            ApplyOutcome outcome;
            outcome.result = result;
            outcome.conflict_reason = ApplyConflictReason::None;
            outcome.origin_node_id = batch.origin_node_id;
            outcome.last_applied_seq = last_applied_seq;
            outcome.batch_seq = batch.seq;
            return outcome;
        }

        MDBX_txn* checked_external_txn(MDBX_txn* txn,
                                       const char* context) const {
            return checked_txn_env(txn, m_conn->env_handle(), context);
        }

        static std::string apply_conflict_message(const ApplyOutcome& outcome) {
            std::string message = std::string(apply_conflict_reason_name(outcome.conflict_reason)) +
                                  " while applying pushed batch";
            if (outcome.conflict_reason == ApplyConflictReason::SequenceGap) {
                message += " (last_applied_seq=" +
                           std::to_string(outcome.last_applied_seq) +
                           ", batch_seq=" + std::to_string(outcome.batch_seq) + ")";
            } else if (outcome.conflict_reason ==
                       ApplyConflictReason::InconsistentBatchDbiFlags) {
                message += " (dbi='" + outcome.dbi_name +
                           "', expected_flags=" +
                           std::to_string(outcome.expected_dbi_flags) +
                           ", incoming_flags=" +
                           std::to_string(outcome.incoming_dbi_flags) + ")";
            } else if (outcome.conflict_reason ==
                       ApplyConflictReason::ExistingDbiFlagsMismatch) {
                message += " (dbi='" + outcome.dbi_name +
                           "', incoming_flags=" +
                           std::to_string(outcome.incoming_dbi_flags);
                if (outcome.actual_dbi_flags_available) {
                    message += ", actual_flags=" +
                               std::to_string(outcome.actual_dbi_flags);
                } else {
                    message += ", actual_flags=unknown";
                }
                message += ", mdbx_error_code=" +
                           std::to_string(outcome.mdbx_error_code) + ")";
            } else if (outcome.conflict_reason == ApplyConflictReason::ReservedDbiName ||
                       outcome.conflict_reason == ApplyConflictReason::PhysicalKeyMismatch) {
                message += " (dbi='" + outcome.dbi_name + "')";
            }
            return message;
        }

        static void add_unique_dbi_name(std::vector<std::string>& names,
                                        const std::string& dbi_name) {
            for (std::size_t i = 0; i < names.size(); ++i) {
                if (names[i] == dbi_name) {
                    return;
                }
            }
            names.push_back(dbi_name);
        }

        void collect_logical_affected_dbis(
                const std::vector<LogicalChange>& changes,
                std::vector<std::string>& names) const {
            for (std::size_t i = 0; i < changes.size(); ++i) {
                ILogicalTableAdapter* adapter =
                    m_logical_registry.find(changes[i].schema.schema_id);
                if (adapter == nullptr) {
                    continue;
                }
                const std::vector<std::string> dbis =
                    adapter->affected_dbis();
                for (std::size_t j = 0; j < dbis.size(); ++j) {
                    add_unique_dbi_name(names, dbis[j]);
                }
            }
        }

        LogicalApplyResult validate_logical_schema_markers(
                MDBX_txn* txn,
                const std::vector<LogicalChange>& changes) const {
            std::vector<std::string> checked_schema_ids;

            for (std::size_t i = 0; i < changes.size(); ++i) {
                const std::string& schema_id = changes[i].schema.schema_id;
                bool already_checked = false;
                for (std::size_t j = 0; j < checked_schema_ids.size(); ++j) {
                    if (checked_schema_ids[j] == schema_id) {
                        already_checked = true;
                        break;
                    }
                }
                if (already_checked) {
                    continue;
                }

                ILogicalTableAdapter* adapter =
                    m_logical_registry.find(schema_id);
                if (adapter == nullptr) {
                    return LogicalApplyResult::failure(
                        "No logical adapter registered for schema id");
                }

                const LogicalApplyResult marker_result =
                    validate_logical_adapter_marker(
                        txn, m_conn->env_handle(), *adapter);
                if (!marker_result.ok) return marker_result;

                checked_schema_ids.push_back(schema_id);
            }

            return LogicalApplyResult::success();
        }

        LogicalApplyResult validate_ordered_logical_schema_origins(
                MDBX_txn* txn,
                const std::vector<LogicalChange>& changes,
                const NodeId& origin) const {
            SchemaRegistryStore schemas(m_conn->env_handle());
            std::vector<std::string> checked_schema_ids;

            for (std::size_t i = 0; i < changes.size(); ++i) {
                const std::string& schema_id = changes[i].schema.schema_id;
                if (std::find(checked_schema_ids.begin(),
                              checked_schema_ids.end(),
                              schema_id) != checked_schema_ids.end()) {
                    continue;
                }

                ILogicalTableAdapter* adapter = m_logical_registry.find(schema_id);
                if (adapter == nullptr) {
                    return LogicalApplyResult::failure(
                        "No logical adapter registered for schema id");
                }
                if (!adapter->requires_ordered_delivery()) {
                    checked_schema_ids.push_back(schema_id);
                    continue;
                }

                LogicalSchemaRecord record;
                if (!schemas.get(txn, schema_id, record)) {
                    return LogicalApplyResult::failure(
                        "Persistent logical schema marker is missing");
                }
                if (record.kind != changes[i].schema.kind ||
                    record.schema_version != changes[i].schema.schema_version) {
                    return LogicalApplyResult::failure(
                        "Persistent logical schema marker does not match ordered delivery");
                }
                if (is_zero_sync_id(record.ordered_delivery_origin_node_id)) {
                    return LogicalApplyResult::failure(
                        "Persistent logical schema marker has no ordered delivery origin");
                }
                if (compare_node_id(record.ordered_delivery_origin_node_id,
                                    origin) != 0) {
                    return LogicalApplyResult::failure(
                        "Logical ordered delivery origin does not match schema marker");
                }
                checked_schema_ids.push_back(schema_id);
            }

            return LogicalApplyResult::success();
        }

        static std::uint32_t persistent_dbi_flags_mask() {
            return static_cast<std::uint32_t>(MDBX_REVERSEKEY) |
                   static_cast<std::uint32_t>(MDBX_DUPSORT) |
                   static_cast<std::uint32_t>(MDBX_INTEGERKEY) |
                   static_cast<std::uint32_t>(MDBX_DUPFIXED) |
                   static_cast<std::uint32_t>(MDBX_INTEGERDUP) |
                   static_cast<std::uint32_t>(MDBX_REVERSEDUP);
        }

        static std::uint32_t persistent_dbi_flags(std::uint32_t dbi_flags) {
            return dbi_flags & persistent_dbi_flags_mask();
        }

        static void validate_full_snapshot_import_options(
                const FullSnapshotImportOptions& options) {
            if (options.max_staged_operations == 0u ||
                options.max_staged_bytes == 0u) {
                throw std::invalid_argument(
                    "full snapshot import bounds must be non-zero");
            }
        }

        static bool full_snapshot_manifest_equal(
                const std::vector<FullSnapshotManifestEntry>& lhs,
                const std::vector<FullSnapshotManifestEntry>& rhs) {
            if (lhs.size() != rhs.size()) return false;
            for (std::size_t i = 0u; i < lhs.size(); ++i) {
                if (lhs[i].dbi_name != rhs[i].dbi_name ||
                    lhs[i].dbi_flags != rhs[i].dbi_flags) {
                    return false;
                }
            }
            return true;
        }

        static std::uint64_t full_snapshot_operation_bytes(
                const ChangeOp& op) {
            const std::uint64_t fixed =
                static_cast<std::uint64_t>(sizeof(ChangeOp));
            const std::uint64_t name =
                static_cast<std::uint64_t>(op.dbi_name.size());
            const std::uint64_t key =
                static_cast<std::uint64_t>(op.storage_key.size());
            const std::uint64_t value =
                static_cast<std::uint64_t>(op.value.size());
            if (name > (std::numeric_limits<std::uint64_t>::max)() - fixed ||
                key > (std::numeric_limits<std::uint64_t>::max)() - fixed - name ||
                value > (std::numeric_limits<std::uint64_t>::max)() - fixed - name - key) {
                throw std::length_error(
                    "full snapshot operation size overflow");
            }
            return fixed + name + key + value;
        }

        struct BatchDbiFlags {
            std::string name;
            std::uint32_t flags;
        };

        static bool collect_batch_dbi_flags(const ChangeBatch& batch,
                                            std::vector<BatchDbiFlags>& dbis,
                                            ApplyOutcome* outcome) {
            dbis.clear();
            std::unordered_map<std::string, std::vector<BatchDbiFlags>::size_type> index_by_name;
            for (const ChangeOp& op : batch.ops) {
                if (is_reserved_dbi_name(op.dbi_name)) {
                    if (outcome != nullptr) {
                        outcome->result = ApplyResult::Conflict;
                        outcome->conflict_reason =
                            ApplyConflictReason::ReservedDbiName;
                        outcome->dbi_name = op.dbi_name;
                        outcome->incoming_dbi_flags =
                            persistent_dbi_flags(op.dbi_flags);
                    }
                    return false;
                }
                const std::uint32_t flags = persistent_dbi_flags(op.dbi_flags);
                const std::pair<
                    std::unordered_map<std::string, std::vector<BatchDbiFlags>::size_type>::iterator,
                    bool> inserted =
                    index_by_name.insert(std::make_pair(op.dbi_name, dbis.size()));
                if (inserted.second) {
                    BatchDbiFlags entry;
                    entry.name = op.dbi_name;
                    entry.flags = flags;
                    dbis.push_back(entry);
                    continue;
                }
                const BatchDbiFlags& existing = dbis[inserted.first->second];
                if (existing.flags != flags) {
                    if (outcome != nullptr) {
                        outcome->result = ApplyResult::Conflict;
                        outcome->conflict_reason =
                            ApplyConflictReason::InconsistentBatchDbiFlags;
                        outcome->dbi_name = op.dbi_name;
                        outcome->expected_dbi_flags = existing.flags;
                        outcome->incoming_dbi_flags = flags;
                    }
                    return false;
                }
            }
            return true;
        }

        bool open_existing_user_dbi(MDBX_txn* txn,
                                    const std::string& name,
                                    std::uint32_t dbi_flags,
                                    MDBX_dbi& dbi,
                                    int& error_code, bool* builtin = nullptr) const {
            error_code = MDBX_SUCCESS;
            const std::uint32_t open_dbi_flags = persistent_dbi_flags(dbi_flags);
            const auto existing = dbi_detail::lookup_named_dbi(txn, name);
            if (!existing.found) {
                dbi = 0;
                return true;
            }
            // Probing with incompatible flags can unbind another live wrapper
            // on libmdbx 0.14. Preserve the legacy missing-INTEGERKEY case.
            const auto actual = persistent_dbi_flags(static_cast<std::uint32_t>(existing.flags));
            if (actual != open_dbi_flags &&
                actual != (open_dbi_flags | static_cast<std::uint32_t>(MDBX_INTEGERKEY))) {
                dbi = 0;
                error_code = MDBX_INCOMPATIBLE;
                return false;
            }
            const int rc = m_conn->open_sync_user_dbi(txn, name, existing.flags, dbi, builtin);
            if (rc == MDBX_INCOMPATIBLE || rc == MDBX_EINVAL) {
                dbi = 0;
                error_code = rc;
                return false;
            }
            check_mdbx(rc, "SyncEngine: failed to preflight user DBI '" + name + "'");
            return true;
        }

        static bool read_existing_user_dbi_flags(MDBX_txn* txn,
                                                 const std::string& name,
                                                 std::uint32_t& actual_flags) {
            const auto info = dbi_detail::lookup_named_dbi(txn, name);
            actual_flags = persistent_dbi_flags(static_cast<std::uint32_t>(info.flags));
            return info.found;
        }

        static bool existing_user_dbi_has_entries(
                MDBX_txn* txn, const std::string& name) {
            const auto info = dbi_detail::lookup_named_dbi(txn, name);
            return info.found && info.stat.ms_entries != 0u;
        }

        bool preflight_batch_user_dbis(MDBX_txn* txn,
                                       const std::vector<BatchDbiFlags>& dbis,
                                       ApplyCache& cache,
                                       ApplyOutcome* outcome) const {
            for (std::vector<BatchDbiFlags>::const_iterator it = dbis.begin();
                 it != dbis.end(); ++it) {
                MDBX_dbi dbi = 0;
                int error_code = MDBX_SUCCESS;
                ApplyBinding binding;
                if (!open_existing_user_dbi(txn, it->name, it->flags, dbi, error_code, &binding.builtin)) {
                    if (outcome != nullptr) {
                        outcome->result = ApplyResult::Conflict;
                        outcome->conflict_reason =
                            ApplyConflictReason::ExistingDbiFlagsMismatch;
                        outcome->dbi_name = it->name;
                        outcome->incoming_dbi_flags = it->flags;
                        outcome->actual_dbi_flags_available =
                            read_existing_user_dbi_flags(txn,
                                                         it->name,
                                                         outcome->actual_dbi_flags);
                        outcome->mdbx_error_code = error_code;
                    }
                    return false;
                }
                if (dbi != 0) {
                    binding.dbi = dbi;
                    cache[it->name] = binding;
                }
            }
            return true;
        }

        static std::vector<std::uint8_t> make_changelog_key(const NodeId& origin,
                                                            std::uint64_t seq) {
            std::vector<std::uint8_t> out(24);
            std::memcpy(out.data(), origin.data(), 16);
            detail::write_u64_be(seq, out.data() + 16);
            return out;
        }

        static NodeId changelog_key_origin(const MDBX_val& key) {
            if (key.iov_len != 24) {
                throw std::runtime_error("SyncEngine: invalid changelog key size");
            }
            NodeId origin{};
            std::memcpy(origin.data(), key.iov_base, 16);
            return origin;
        }

        static std::uint64_t changelog_key_seq(const MDBX_val& key) {
            if (key.iov_len != 24) {
                throw std::runtime_error("SyncEngine: invalid changelog key size");
            }
            const std::uint8_t* bytes = static_cast<const std::uint8_t*>(key.iov_base);
            return detail::read_u64_be(bytes + 16);
        }

        static bool changelog_key_matches_origin(const MDBX_val& key,
                                                 const NodeId& origin) {
            return compare_node_id(changelog_key_origin(key), origin) == 0;
        }

        static bool origin_is_at_tail(const PullOrigin& origin,
                                      const PullRequest& request) {
            return request.have.last_seq_for(origin.first) >= origin.second;
        }

        static void set_snapshot_required(PullResponse& out,
                                          const PullOrigin& origin,
                                          std::uint64_t have_seq,
                                          bool earliest_known,
                                          std::uint64_t earliest_seq) {
            out.ok = false;
            out.batches.clear();
            out.has_more = false;
            out.error_code = SyncResponseErrorCode::SnapshotRequired;
            out.error_retryable = false;
            out.error = "requested changelog history was pruned for origin";
            out.error += " (have_seq=" + std::to_string(have_seq);
            out.error += ", tail_seq=" + std::to_string(origin.second);
            if (earliest_known) {
                out.error += ", earliest_retained_seq=" +
                             std::to_string(earliest_seq);
            } else {
                out.error += ", earliest_retained_seq=none";
            }
            out.error += ")";
        }

        static void set_batch_too_large(PullResponse& out,
                                        const NodeId& origin,
                                        std::uint64_t seq,
                                        std::uint64_t batch_bytes,
                                        std::uint64_t limit) {
            (void)origin;
            out.ok = false;
            out.batches.clear();
            out.has_more = false;
            out.error_code = SyncResponseErrorCode::BatchTooLarge;
            out.error_retryable = false;
            out.error = "retained changelog batch exceeds max_single_batch_bytes";
            out.error += " (seq=" + std::to_string(seq);
            out.error += ", batch_bytes=" + std::to_string(batch_bytes);
            out.error += ", max_single_batch_bytes=" + std::to_string(limit);
            out.error += ")";
        }

        static bool request_has_retained_start(MDBX_txn* txn,
                                               MDBX_dbi dbi,
                                               const PullOrigin& origin,
                                               const PullRequest& request,
                                               PullResponse& out) {
            if (origin_is_at_tail(origin, request)) {
                return true;
            }
            const std::uint64_t have_seq =
                request.have.last_seq_for(origin.first);
            if (have_seq == std::numeric_limits<std::uint64_t>::max()) {
                return true;
            }
            std::uint64_t earliest_seq = 0;
            const bool earliest_known =
                dbi != 0 && changelog_earliest_seq(txn, dbi, origin.first, earliest_seq);
            if (!earliest_known) {
                set_snapshot_required(out, origin, have_seq, false, earliest_seq);
                return false;
            }
            if (have_seq + 1 < earliest_seq) {
                set_snapshot_required(out, origin, have_seq,
                                      true, earliest_seq);
                return false;
            }
            return true;
        }

        static void merge_sync_cursor_max(SyncCursor& target,
                                          const SyncCursor& source) {
            for (std::map<NodeId, std::uint64_t>::const_iterator it =
                    source.last_seq_by_origin.begin();
                 it != source.last_seq_by_origin.end(); ++it) {
                const std::uint64_t current = target.last_seq_for(it->first);
                if (it->second > current) {
                    target.last_seq_by_origin[it->first] = it->second;
                }
            }
        }

        // Legacy logs may predate the optional origin index. Seek to each
        // origin's last retained key without decoding or copying its values.
        static void collect_changelog_tails(MDBX_txn* txn, MDBX_dbi dbi,
                                             SyncCursor& out) {
            MDBX_cursor* raw = nullptr;
            check_mdbx(mdbx_cursor_open(txn, dbi, &raw),
                       "pull_full: origin cursor open failed");
            CursorGuard guard(raw);
            MDBX_val k, v;
            int rc = mdbx_cursor_get(raw, &k, &v, MDBX_FIRST);
            while (rc == MDBX_SUCCESS) {
                const NodeId origin = changelog_key_origin(k);
                auto key_buf = make_changelog_key(origin,
                    (std::numeric_limits<std::uint64_t>::max)());
                MDBX_val last = {key_buf.data(), key_buf.size()};
                check_mdbx(mdbx_cursor_get(raw, &last, &v, MDBX_TO_KEY_LESSER_OR_EQUAL),
                           "pull_full: origin tail lookup failed");
                if (!changelog_key_matches_origin(last, origin)) {
                    throw std::runtime_error("pull_full: origin tail mismatch");
                }
                out.last_seq_by_origin[origin] = changelog_key_seq(last);
                rc = mdbx_cursor_get(raw, &k, &v, MDBX_NEXT);
            }
            if (rc != MDBX_NOTFOUND) {
                check_mdbx(rc, "pull_full: origin cursor walk failed");
            }
        }

        SyncCursor collect_known_tail(MDBX_txn* txn, MDBX_dbi changelog_dbi,
                                      bool require_evidence = false) const {
            SyncCursor out;
            // A nonempty index may still omit a retained origin or lag it.
            // One seek per origin, independent of the number of retained batches.
            if (changelog_dbi != 0) collect_changelog_tails(txn, changelog_dbi, out);
            MetaStore meta(m_conn->env_handle());
            if (meta.open_existing(txn)) {
                SyncCursor history;
                history.last_seq_by_origin = meta.changelog_floors(txn);
                merge_sync_cursor_max(out, history);
            }
            // An unconfirmed higher index entry is a gap hint on pull.
            // It must never grant a complete bootstrap position.
            OriginIndexStore origins(m_conn->env_handle());
            if (origins.open_existing(txn)) {
                for (const auto& entry : origins.origin_tails(txn)) {
                    if (entry.last_seq <= out.last_seq_for(entry.origin)) continue;
                    if (require_evidence) {
                        throw std::logic_error("Cannot prove complete snapshot changelog tail");
                    }
                    out.last_seq_by_origin[entry.origin] = entry.last_seq;
                }
            }
            return out;
        }

        static bool pull_origin_batches(MDBX_txn* txn,
                                        MDBX_dbi dbi,
                                        const PullOrigin& entry,
                                        const PullRequest& request,
                                        PullResponse& out,
                                        std::size_t& total_bytes) {
            const NodeId& origin = entry.first;
            const std::uint64_t have_seq = request.have.last_seq_for(origin);
            std::uint64_t through = have_seq;
            if (have_seq == std::numeric_limits<std::uint64_t>::max()) {
                return false;
            }

            MDBX_cursor* raw = nullptr;
            check_mdbx(mdbx_cursor_open(txn, dbi, &raw),
                       "pull_full: origin batch cursor open failed");
            CursorGuard guard(raw);

            std::vector<std::uint8_t> key_buf = make_changelog_key(origin, have_seq + 1);
            MDBX_val k = { key_buf.empty() ? nullptr : &key_buf[0], key_buf.size() };
            MDBX_val v;
            int rc = mdbx_cursor_get(raw, &k, &v, MDBX_SET_RANGE);
            while (rc == MDBX_SUCCESS && changelog_key_matches_origin(k, origin)) {
                if (out.batches.size() >= request.max_batches ||
                    total_bytes >= request.max_bytes) {
                    return true;
                }

                const std::uint64_t key_seq = changelog_key_seq(k);
                if (key_seq != through + 1u) {
                    set_snapshot_required(out, entry, have_seq, true, key_seq);
                    return true;
                }
                if (v.iov_len > request.max_single_batch_bytes) {
                    set_batch_too_large(
                        out, origin, key_seq,
                        static_cast<std::uint64_t>(v.iov_len),
                        request.max_single_batch_bytes);
                    return true;
                }
                std::vector<std::uint8_t> buf(v.iov_len);
                if (v.iov_len > 0) {
                    std::memcpy(buf.data(), v.iov_base, v.iov_len);
                }
                const ChangeBatch batch = ChangeBatchCodec::decode_exact(buf);
                if (compare_node_id(batch.origin_node_id, origin) != 0 ||
                    batch.seq != key_seq) {
                    throw std::runtime_error("SyncEngine: changelog key/value mismatch");
                }

                out.batches.push_back(batch);
                through = key_seq;
                total_bytes += v.iov_len;
                rc = mdbx_cursor_get(raw, &k, &v, MDBX_NEXT);
            }
            if (rc != MDBX_SUCCESS && rc != MDBX_NOTFOUND) {
                check_mdbx(rc, "pull_full: origin batch cursor walk failed");
            }
            if (through < entry.second) {
                set_snapshot_required(out, entry, have_seq, false, 0u);
                return true;
            }
            return false;
        }

        static bool changelog_earliest_seq(MDBX_txn* txn,
                                           MDBX_dbi dbi,
                                           const NodeId& origin,
                                           std::uint64_t& out) {
            MDBX_cursor* raw = nullptr;
            check_mdbx(mdbx_cursor_open(txn, dbi, &raw),
                       "pull_full: earliest retained cursor open failed");
            CursorGuard guard(raw);

            std::vector<std::uint8_t> key_buf = make_changelog_key(origin, 0);
            MDBX_val k = {
                key_buf.empty() ? nullptr : &key_buf[0],
                key_buf.size()
            };
            MDBX_val v;
            const int rc = mdbx_cursor_get(raw, &k, &v, MDBX_SET_RANGE);
            if (rc == MDBX_NOTFOUND) {
                return false;
            }
            check_mdbx(rc, "pull_full: earliest retained cursor get failed");
            if (!changelog_key_matches_origin(k, origin)) {
                return false;
            }
            out = changelog_key_seq(k);
            return true;
        }

        /// \brief Opens \c _mdbxc_changelog read-only when it exists; 0 otherwise.
        static MDBX_dbi open_changelog_ro(MDBX_txn* txn) {
            return open_store_ro(txn, "_mdbxc_changelog");
        }

        /// \brief Opens \c _mdbxc_applied read-only when it exists; 0 otherwise.
        static MDBX_dbi open_applied_ro(MDBX_txn* txn) {
            return open_store_ro(txn, "_mdbxc_applied");
        }

        static MDBX_dbi open_store_ro(MDBX_txn* txn, const char* name) {
            if (!dbi_detail::named_dbi_exists(txn, std::string(name))) {
                return 0;
            }
            MDBX_dbi dbi = 0;
            const int rc = mdbx_dbi_open(
                txn, name, static_cast<MDBX_db_flags_t>(0), &dbi);
            check_mdbx(rc, std::string("SyncEngine: failed to open store '") + name + "'");
            return dbi;
        }

        static SyncCursor read_applied_cursor(MDBX_txn* txn, SyncCursor cur) {
            MDBX_dbi applied_dbi = open_applied_ro(txn);
            if (applied_dbi == 0) return cur;
            MDBX_cursor* raw = nullptr;
            check_mdbx(mdbx_cursor_open(txn, applied_dbi, &raw),
                       "applied_cursor: cursor open failed");
            try {
                MDBX_val k, v;
                int rc = mdbx_cursor_get(raw, &k, &v, MDBX_FIRST);
                while (rc == MDBX_SUCCESS) {
                    NodeId origin{};
                    if (k.iov_len != origin.size() || v.iov_len != 8u) {
                        throw std::runtime_error("applied_cursor: invalid origin or sequence size");
                    }
                    std::memcpy(origin.data(), k.iov_base, origin.size());
                    cur.last_seq_by_origin[origin] = detail::read_u64_le(
                        static_cast<const std::uint8_t*>(v.iov_base));
                    rc = mdbx_cursor_get(raw, &k, &v, MDBX_NEXT);
                }
                if (rc != MDBX_SUCCESS && rc != MDBX_NOTFOUND) {
                    check_mdbx(rc, "applied_cursor: cursor walk failed");
                }
            } catch (...) {
                mdbx_cursor_close(raw);
                throw;
            }
            mdbx_cursor_close(raw);
            return cur;
        }

        ApplyBinding resolve_user_dbi(MDBX_txn* txn,
                                  const std::string& name,
                                  std::uint32_t dbi_flags,
                                  ApplyCache& cache) const {
            auto it = cache.find(name);
            if (it != cache.end()) {
                return it->second;
            }
            ApplyBinding binding;
            const std::uint32_t open_dbi_flags = persistent_dbi_flags(dbi_flags);
            const MDBX_db_flags_t open_flags = static_cast<MDBX_db_flags_t>(
                open_dbi_flags | static_cast<std::uint32_t>(MDBX_CREATE));
            int rc = m_conn->open_sync_user_dbi(txn, name, open_flags, binding.dbi, &binding.builtin);
            if (rc == MDBX_INCOMPATIBLE &&
                (open_dbi_flags & static_cast<std::uint32_t>(MDBX_INTEGERKEY)) == 0) {
                // Compatibility path for batches produced before dbi_flags
                // capture was implemented. Existing integer-key DBIs may
                // reject open_flags=MDBX_CREATE with MDBX_INCOMPATIBLE.
                const MDBX_db_flags_t integer_flags = static_cast<MDBX_db_flags_t>(
                    static_cast<std::uint32_t>(open_flags) |
                    static_cast<std::uint32_t>(MDBX_INTEGERKEY));
                rc = m_conn->open_sync_user_dbi(txn, name, integer_flags, binding.dbi, &binding.builtin);
            }
            check_mdbx(rc, "SyncEngine: failed to open user DBI '" + name + "'");
            cache[name] = binding;
            return binding;
        }

        bool apply_lww_one_op(
                MDBX_txn* txn,
                const ChangeOp& op,
                const NodeId& origin,
                std::uint64_t sequence,
                ApplyCache& cache,
                IdentityIndexStore& identity_index) const {
            IdentityIndexValue current;
            if (identity_index.get(txn, op.dbi_name, op.storage_key, current)) {
                if (op.revision_key < current.revision_key) return true;
                if (op.revision_key == current.revision_key &&
                    compare_node_id(origin, current.origin_node_id) <= 0) {
                    return true;
                }
            }
            if (!apply_one_op(txn, op, cache)) return false;
            IdentityIndexValue marker;
            marker.storage_key = op.storage_key;
            marker.origin_node_id = origin;
            marker.seq = sequence;
            marker.revision_key = op.revision_key;
            if (op.op_type == ChangeOpType::Delete) {
                identity_index.tombstone(txn, op.dbi_name, op.storage_key, marker);
            } else {
                identity_index.put(txn, op.dbi_name, op.storage_key, marker);
            }
            return true;
        }

        bool validate_versioned_dbi_batch(
                MDBX_txn* txn,
                const ChangeBatch& batch,
                VersionedDbiStore& registry,
                std::vector<bool>& versioned_ops,
                ApplyOutcome* outcome) const {
            versioned_ops.clear();
            versioned_ops.reserve(batch.ops.size());
            for (std::size_t i = 0u; i < batch.ops.size(); ++i) {
                const ChangeOp& op = batch.ops[i];
                const bool is_versioned = registry.contains(txn, op.dbi_name);
                versioned_ops.push_back(is_versioned);
                const bool has_revision =
                    (op.op_flags & OP_HAS_REVISION_KEY) != 0 ||
                    !op.revision_key.empty();
                if (!is_versioned) {
                    if (!has_revision) {
                        continue;
                    }
                    if (outcome != nullptr) {
                        outcome->result = ApplyResult::Conflict;
                        outcome->conflict_reason =
                            ApplyConflictReason::UnexpectedLwwRevision;
                        outcome->dbi_name = op.dbi_name;
                    }
                    return false;
                }
                if (m_policy != ConflictPolicy::LastWriterWins) {
                    if (outcome != nullptr) {
                        outcome->result = ApplyResult::Conflict;
                        outcome->conflict_reason =
                            ApplyConflictReason::LwwPolicyDisabled;
                        outcome->dbi_name = op.dbi_name;
                    }
                    return false;
                }
                if (!has_revision || op.revision_key.empty()) {
                    if (outcome != nullptr) {
                        outcome->result = ApplyResult::Conflict;
                        outcome->conflict_reason =
                            ApplyConflictReason::MissingLwwRevision;
                        outcome->dbi_name = op.dbi_name;
                    }
                    return false;
                }
                if ((op.op_flags & OP_HAS_IDENTITY_KEY) != 0 ||
                    (op.op_type != ChangeOpType::Put &&
                     op.op_type != ChangeOpType::Delete)) {
                    if (outcome != nullptr) {
                        outcome->result = ApplyResult::Conflict;
                        outcome->conflict_reason =
                            ApplyConflictReason::UnsupportedLwwOperation;
                        outcome->dbi_name = op.dbi_name;
                    }
                    return false;
                }
            }
            return true;
        }

        bool apply_one_op(MDBX_txn* txn,
                          const ChangeOp& op,
                          ApplyCache& cache) const {
            const auto binding = resolve_user_dbi(txn, op.dbi_name, op.dbi_flags, cache);
            const auto dbi = binding.dbi;
            MDBX_val k = SerializeScratch::view(op.storage_key.data(), op.storage_key.size());
            if (!binding.builtin && op.op_type != ChangeOpType::ClearTable) {
                MDBX_val stored;
                if (dbi_detail::different_representative(txn, dbi, k, stored)) return false;
            }
            switch (op.op_type) {
                case ChangeOpType::Put: {
                    MDBX_val v = { op.value.empty() ? nullptr
                                                     : const_cast<std::uint8_t*>(op.value.data()),
                                   op.value.size() };
                    check_mdbx(mdbx_put(txn, dbi, &k, &v, MDBX_UPSERT),
                               "SyncEngine: mdbx_put failed for DBI '" + op.dbi_name + "'");
                    return true;
                }
                case ChangeOpType::Delete: {
                    const int rc = mdbx_del(txn, dbi, &k, nullptr);
                    if (rc != MDBX_SUCCESS && rc != MDBX_NOTFOUND) {
                        check_mdbx(rc, "SyncEngine: mdbx_del failed for DBI '" + op.dbi_name + "'");
                    }
                    // Delete and clear keep the DBI alive. Reopening an empty table with
                    // legacy flags can silently replace its preflighted integer order.
                    return true;
                }
                case ChangeOpType::ClearTable: {
                    check_mdbx(mdbx_drop(txn, dbi, 0),
                               "SyncEngine: mdbx_drop failed for DBI '" + op.dbi_name + "'");
                    return true;
                }
            }
            throw std::logic_error("SyncEngine: unknown ChangeOpType");
        }

        std::shared_ptr<Connection> m_conn;
        ConflictPolicy              m_policy;
        LogicalTableRegistry        m_logical_registry;
        FullSnapshotExportOptions   m_full_snapshot_options;
        mutable std::mutex          m_full_snapshot_mutex;
        std::map<std::string, std::shared_ptr<FullSnapshotSession>>
                                    m_full_snapshot_sessions;
        std::size_t                  m_full_snapshot_creating = 0u;
#if defined(MDBXC_TEST_LOGICAL_RECOVERY_MATERIALIZATION_CHECKPOINT)
        std::function<void()>        m_logical_recovery_materialization_checkpoint;
#endif
        FullSnapshotImportOptions    m_full_snapshot_import_options;
        mutable std::mutex           m_full_snapshot_import_mutex;
        std::unique_ptr<FullSnapshotImportSession>
                                    m_full_snapshot_import_session;
    };

    namespace detail {
        // One dispatch, never reused. If building a transport response fails
        // before hand-off, roll back only this call's newly published start.
        class SnapshotReply {
        public:
            explicit SnapshotReply(SyncEngine& engine) : m_engine(engine), m_start(engine) {}
            PullResponse pull(const PullRequest& request) {
                return m_engine.pull_reply(request, m_start);
            }
            LogicalRecoveryResponse recover(const LogicalRecoveryRequest& request) {
                return m_engine.logical_reply(request, nullptr, m_start);
            }
            void issued() { m_start.issued(); }

        private:
            SyncEngine& m_engine;
            SyncEngine::SnapshotStart m_start;
        };
    } // namespace detail

} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_ENGINE_SYNCENGINE_HPP_INCLUDED
