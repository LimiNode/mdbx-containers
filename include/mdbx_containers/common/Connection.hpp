#pragma once
#ifndef MDBX_CONTAINERS_HEADER_COMMON_CONNECTION_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_COMMON_CONNECTION_HPP_INCLUDED

/// \file Connection.hpp
/// \brief Manages an MDBX database connection using a provided configuration.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if __cplusplus >= 201703L
#   include <optional>
#   include <shared_mutex>
#endif

#include <mdbx.h>

#include "backup.hpp"
#include "Config.hpp"
#include "Transaction.hpp"

namespace mdbxc {
    class BaseTable;
    class TableSequence;
    class VectorStore;

    /// Effective physical properties at inspection time, not the requested Config.
    struct EnvironmentInfo {
        std::uint64_t lower, current, upper, growth, shrink;
        std::uint32_t page_size;
        unsigned flags;
        bool read_only, write_map, relaxed_sync, transaction_relaxed_sync;
        std::uint32_t max_dbs;
        std::uint64_t catalog_entries; ///< Conservative: includes unnamed-table application rows.
        std::size_t max_key_bytes, max_value_bytes, max_dupsort_value_bytes;
        /// Unnamed table's ms_mod_txnid, including named descriptors; zero gives no evidence.
        /// Use a reader or a fresh writer before mutation. Not a commit count or snapshot ID.
        std::uint64_t catalog_last_modification;
    };

    /// Counts in one managed Checked snapshot; not ownership of application schema.
    struct CheckedInventory {
        std::uint64_t user_maps;      ///< Registered maps and singletons, including empty ones.
        std::uint64_t internal_dbis;  ///< Named DBIs reserved by the Checked storage profile.
    };

    enum class TableStatus {
        Missing,       ///< No named table with these exact name bytes in the snapshot.
        Incompatible,  ///< The persistent flags do not match.
        FlagsMatch     ///< Flags match; key and data comparator identities are unverified.
    };

    enum class TableOpenStatus {
        Opened, NotFound, AlreadyExists, FlagsMismatch, UnverifiedComparator
    };

    /// Physical statistics for a named table whose persistent flags match.
    struct TableInfo {
        TableStatus status = TableStatus::Missing;
        std::uint32_t flags = 0; ///< Actual persistent flags if the table exists.
        std::uint64_t entries = 0;
        std::uint64_t branch_pages = 0;
        std::uint64_t leaf_pages = 0;
        std::uint64_t overflow_pages = 0;
        std::uint32_t depth = 0;
        /// Named table's ms_mod_txnid on FlagsMatch; zero gives no evidence.
        /// Use a reader or a fresh writer before mutation. Not a commit count or snapshot ID.
        std::uint64_t last_modification = 0;
    };
    namespace sync {
        class ISyncCaptureSink;
        class ILogicalDbiCapture;
        class ISyncApplyObserver;
        class SyncCaptureScope;
        class ThreadLocalChangeAccumulator;
        class SyncEngine;
        namespace verified { class Node; }
        class VectorStoreLogicalAdapter;
    }

    /// \class Connection
    /// \ingroup mdbxc_core
    /// \brief Manages a single MDBX environment and per-thread transaction tracking.
    ///
    /// Keep one connection per environment for the lifetime of the application
    /// store. Pass it to table constructors during setup and reuse those tables.
    /// Start a short transaction per unit of work, not a connection per request.
    /// A new read transaction sees a fresh snapshot on the same open tables.
    ///
    /// \thread_safety Conditionally thread-safe: table operations may run on
    /// different threads while the connection lifecycle is stable and every
    /// thread uses only its own transaction handles. Lifecycle operations
    /// (`configure()`, `connect()`, `disconnect()`, and destruction) must not
    /// run concurrently with table operations or active transactions. Use
    /// `shutdown()` or `shutdown_for()` to request a coordinated stop.
    ///
    /// \note Internal mutexes protect connection state and manual transaction
    /// registries. They do not make `MDBX_txn*` or MDBX cursors safe to use
    /// from another thread.
    /// \see https://libmdbx.dqdkfa.ru/group__c__transactions.html
    /// \see https://libmdbx.dqdkfa.ru/group__c__opening.html
    class Connection : private TransactionTracker {
#   if MDBXC_SYNC_ENABLED
    public:
        /// \brief Flush captured changes into the managed writer before native commit.
        /// \param txn Borrowed active writer on its owning thread.
        /// \throws std::logic_error If capture has failed. A flush error also prevents commit.
        /// \note Internal transaction callback; applications call commit() instead.
        void on_pre_commit(MDBX_txn* txn) override;
        /// \brief Clears capture state using \p txn only as an identity token.
        /// \details The MDBX transaction may already be terminated after a
        /// native commit error. This method and the attached sink must not
        /// dereference \p txn or pass it to MDBX.
        /// \param txn Opaque identity of the discarded activation, not a usable handle.
        void on_discard(MDBX_txn* txn) noexcept override;
#   endif
    private:
        friend class BaseTable;
        friend class TableSequence;
#   if MDBXC_SYNC_ENABLED
        friend class sync::SyncCaptureScope;
#   endif
    public:

        /// \brief Default constructor.
        Connection() = default;

        /// \brief Constructs a connection using the given MDBX configuration.
        /// \param config Configuration used to initialize the environment.
        explicit Connection(const Config& config);

        /// \brief Destructor. Closes the MDBX environment when no transaction handle is open.
        ///
        /// \warning Lifecycle-only. Destroy the connection after all worker
        /// threads have stopped and all transactions/cursors using the
        /// environment are gone.
        ~Connection();
        
        /// \brief Creates and connects a new shared Connection instance.
        /// \param config Configuration to use for initialization.
        /// \return Shared pointer to the created Connection.
        /// \note Opens the environment immediately. This is not a lookup in a
        /// path-based pool. Reuse an existing connection to the same database.
        static std::shared_ptr<Connection> create(const Config& config);

        /// \brief Qualify a backed-up, offline copy. Requires StorageMode::Checked.
        /// \param config Writable Checked configuration for the isolated copy.
        /// \param inventory Trusted description of every supported legacy table.
        /// \details Only explicitly compatible layouts can be adopted; rebuild changed codecs instead.
        /// A successful call closes its private exclusive connection. Exact
        /// retries verify the recorded claim; they never replace the lineage.
        static void adopt_v101_copy(const Config& config, const V101Inventory& inventory);

        /// \brief Sets the MDBX configuration (must be called before connect()).
        /// \param config New configuration to apply.
        /// \warning Lifecycle-only. Do not call concurrently with table
        /// operations or active transactions.
        void configure(const Config& config);

        /// \brief Connects to the database using the current configuration.
        /// \throws MdbxException on configuration or environment errors.
        /// \warning Lifecycle-only. Call before concurrent table activity.
        void connect();
        
        /// \brief Sets configuration and connects in one step.
        /// \param config Configuration to use.
        /// \note On an open connection a matching storage mode is a no-op;
        /// no other settings are reapplied. InitializeEmpty becomes Checked
        /// after successful initialization. Change policy on a new Connection.
        /// \throws MdbxException with MDBX_INCOMPATIBLE if the requested
        /// storage mode differs from the effective mode of the open connection.
        /// \warning Lifecycle-only. Call before concurrent table activity.
        void connect(const Config& config);

        /// \brief Disconnects from the MDBX environment and releases resources.
        /// \throws MdbxException if closing the environment fails.
        /// \throws MdbxException with MDBX_BUSY if any transaction handle is open.
        /// \note Only MDBX_BUSY preserves the environment. Even a final flush
        /// error retires its tables, sequences and completed writer guards.
        /// \warning Lifecycle-only. Call after all concurrent table activity,
        /// transactions, and MDBX cursors have ended. This method does not wait
        /// for worker threads and does not abort transactions owned by another
        /// thread. Use `shutdown()`/`shutdown_for()` for coordinated closing.
        void disconnect();

        /// \brief Requests shutdown, waits for transaction handles, then disconnects.
        /// \throws std::logic_error if the calling thread owns a transaction handle.
        /// \throws MdbxException if MDBX close fails.
        ///
        /// New transactions are rejected after shutdown is requested. Existing
        /// transaction handles must be closed on their owning threads.
        void shutdown();

        /// \brief Requests shutdown and waits up to \p timeout before disconnecting.
        /// \tparam Rep Representation of the wait duration.
        /// \tparam Period Tick period of the wait duration.
        /// \param timeout Maximum time to wait for open transaction handles.
        /// \return true if the environment was disconnected, false on timeout.
        /// \throws std::logic_error if the calling thread owns a transaction handle.
        /// \throws MdbxException if MDBX close fails after transactions finish.
        ///
        /// When this returns false, shutdown remains requested: new transactions
        /// are still rejected, and the caller may retry `shutdown_for()` or
        /// `shutdown()` after worker threads finish.
        template<class Rep, class Period>
        bool shutdown_for(const std::chrono::duration<Rep, Period>& timeout) {
            if (!request_shutdown()) {
                return true;
            }
            if (!wait_for_no_txn_handles_for(timeout)) {
                return false;
            }
            disconnect();
            return true;
        }

        /// \brief Checks whether the environment is currently open.
        /// \return true if connected, false otherwise.
        bool is_connected() const;

        /// \brief Checks whether the environment is configured read-only.
        /// \return true if the current configuration opens MDBX with MDBX_RDONLY.
        bool is_read_only() const;

        /// \brief Query the effective admission mode.
        /// \return True only after successful Checked initialization or open.
        bool checked_storage() const noexcept { return m_checked_open.load(std::memory_order_acquire); }

        /// \brief Creates a RAII transaction object.
        /// \param mode Transaction mode to open (default: WRITABLE).
        /// \throws MdbxException on MDBX errors.
        /// \return Transaction guard managing the MDBX_txn handle.
        /// \warning The returned transaction belongs to the calling thread.
        /// Do not use or destroy it from another thread.
        Transaction transaction(TransactionMode mode = TransactionMode::WRITABLE);

        /// \brief Check guard ownership, active state and calling thread without opening a transaction.
        /// \details Does not pin a guard. For a cached binding also compare its activation ID.
        /// \param txn Stable guard to inspect on the calling thread.
        /// \return True for an active guard on this connection and thread.
        bool owns_active_transaction(const Transaction& txn) const;
        
        /// \brief Begins a manual transaction (must be committed or rolled back later).
        /// \param mode The transaction mode (default: WRITABLE).
        /// \throws MdbxException If native transaction startup fails.
        /// \throws std::logic_error If disconnected, shutting down or already active on this thread.
        /// \warning Manual transactions are bound to the calling thread.
        void begin(TransactionMode mode = TransactionMode::WRITABLE);
        
        /// \brief Commits the current manual transaction.
        /// \throws MdbxException if no transaction is active or commit/reset fails.
        void commit();

        /// \brief Rolls back the current manual transaction.
        /// \throws MdbxException if no transaction is active or rollback/reset fails.
        void rollback();
        
        /// \brief Returns the transaction associated with the current thread.
        /// \return The active manual guard or nullptr. A separate RAII guard is not returned.
        std::shared_ptr<Transaction> current_txn() const;

        /// \brief Returns the environment handle.
        /// \return Borrowed native environment, or nullptr when disconnected.
        /// \warning Native transactions opened directly on this pointer are not tracked
        /// by coordinated shutdown. Stop and release them before closing the environment.
        MDBX_env* env_handle() noexcept;

        /// \brief Returns the configured proactive DUPSORT duplicate value limit.
        /// \return Maximum duplicate value size, or a non-positive value when disabled.
        int64_t max_dupsort_value_size() const;

        /// \brief Physical limits, geometry, effective flags and catalog size.
        /// Uses the supplied active guard only. No table enumeration.
        /// \param txn Active local guard on the calling thread.
        /// \return Geometry, limits, catalog statistics and actual environment and transaction flags.
        EnvironmentInfo inspect_environment(const Transaction& txn) const;

        /// \brief Count persisted named tables, not client rows or open handle slots.
        /// Explicitly scans the catalog. For a conservative O(1) bound use catalog_entries.
        /// \param txn Active local guard on the calling thread.
        /// \return Number of named DBIs visible in this snapshot, including internal ones.
        std::uint64_t named_table_count(const Transaction& txn) const;

        /// \brief Count maps, including singletons, and internal named DBIs in a Checked profile.
        /// \param txn Active local managed transaction, read or write.
        /// \return Counts from the caller's snapshot, including its own pending registrations.
        /// \throws std::invalid_argument if the transaction is not active and local.
        /// \throws MdbxException on Unchecked, inconsistent counts or MDBX failure.
        /// \complexity A bounded number of catalog point reads and stat calls; no enumeration.
        /// \thread_safety Conditionally thread-safe: use a local guard per calling thread.
        /// \note Not a schema-ownership check or a fresh full audit. Requires the Checked
        /// exclusive-ownership contract: do not modify DBIs, MainDB or MXCT via native handles.
        CheckedInventory inspect_checked_inventory(const Transaction& txn) const;

        /// \brief Inspect the caller's catalog without opening a named DBI.
        /// \param name Exact application DBI name, not a path or a key alias.
        /// \param txn Active local guard on the calling thread.
        /// \param expected Exact persistent flags, not open or create flags.
        /// \return Table status and flags; statistics are valid only on FlagsMatch.
        /// \throws std::invalid_argument for an invalid guard, name, or flag mask.
        /// \throws MdbxException on storage failure.
        /// \note Scans the catalog and stops at the matching name. Comparator identity
        /// is not inspected. This is a setup/diagnostic operation, not a hot-path lookup.
        TableInfo inspect_table(const std::string& name, const Transaction& txn,
                                MDBX_db_flags_t expected = MDBX_DB_DEFAULTS) const;

        /// \brief Check persistent flags implied by a key type.
        /// \details Matching flags do not prove integer width, codec or comparator identity.
        /// \tparam KeyT Key type used to select the expected flags.
        /// \param name Application DBI name as for inspect_table().
        /// \param txn Active local guard on the calling thread.
        /// \return Status, flags and statistics as for inspect_table().
        template<class KeyT>
        TableInfo inspect_table_for(const std::string& name, const Transaction& txn) const {
            return inspect_table(name, txn, get_mdbx_flags<KeyT>());
        }

#       if MDBXC_SYNC_ENABLED
        /// \brief Attaches a non-owning \c ISyncCaptureSink.
        /// \details Pass \c nullptr to disable change capture. The pointer is
        /// non-owning; the sink must outlive the \c Connection period during
        /// which it is attached.
        /// \warning Lifecycle-only. Do not call concurrently with table
        ///          operations or active transactions.
        /// \param sink Borrowed capture sink or nullptr to detach.
        void attach_sync_capture(sync::ISyncCaptureSink* sink);

        /// \brief Detaches the currently attached \c ISyncCaptureSink.
        /// \details Safe to call when no sink is attached.
        /// \warning Lifecycle-only. Do not call concurrently with table
        ///          operations or active transactions.
        void detach_sync_capture();

        /// \brief Returns the currently attached \c ISyncCaptureSink or \c nullptr.
        /// \return Borrowed pointer valid only while its owner keeps it attached and alive.
        sync::ISyncCaptureSink* sync_capture() const;

        /// \brief Rejects legacy typed logical sessions for a durably automatic-bound DBI.
        /// \details This preserves the binding's single authoritative local
        /// capture route. It is a validation operation and does not enable
        /// capture suppression or mutation.
        /// \param txn Borrowed active transaction for this environment.
        /// \param dbi_name Exact DBI whose automatic registration must be absent.
        /// \throws std::logic_error For a DBI already using automatic logical capture.
        void ensure_logical_dbi_capture_session_supported(
            MDBX_txn* txn, const std::string& dbi_name) const;

        /// \brief Temporarily suppresses sync capture for one writable transaction.
        /// \details Intended for incoming logical sync apply paths that must
        /// write through public table wrappers without re-publishing the same
        /// incoming change as a local raw \c ChangeOp.
        /// Managed suppression ends at guard destruction or transaction completion,
        /// whichever comes first. The connection must outlive the guard. With an
        /// unmanaged handle, destroy the guard before ending the native transaction.
        class SyncCaptureSuppressionScope {
        public:
            SyncCaptureSuppressionScope(Connection& connection, MDBX_txn* txn);
            ~SyncCaptureSuppressionScope() noexcept;

            SyncCaptureSuppressionScope(
                const SyncCaptureSuppressionScope&) = delete;
            SyncCaptureSuppressionScope& operator=(
                const SyncCaptureSuppressionScope&) = delete;
            SyncCaptureSuppressionScope(
                SyncCaptureSuppressionScope&&) = delete;
            SyncCaptureSuppressionScope& operator=(
                SyncCaptureSuppressionScope&&) = delete;

        private:
            Connection* m_connection;
        };

        /// \brief Returns the remote sync-apply invalidation generation.
        /// \details The value increments after a successful
        /// \c SyncEngine::handle_push() commit that applied at least one
        /// incoming batch. Table/view wrappers with RAM caches may compare a
        /// stored generation with this value and rebuild when it changes.
        /// \return Local cache invalidation generation, not a durable replication cursor.
        std::uint64_t sync_apply_generation() const;

        /// \brief Registers a non-owning sync apply observer.
        /// \details The observer is called after successful sync apply
        /// commits that changed user data. The pointer is non-owning; the
        /// observer must outlive the registration. Observer callbacks run
        /// after the connection apply/write barrier is released, and observer
        /// exceptions are swallowed.
        /// \param observer Borrowed observer; keep it alive through removal and any active callback.
        /// \return Token that can be passed to
        /// \c remove_sync_apply_observer().
        /// \throws std::invalid_argument if \p observer is null.
        std::uint64_t add_sync_apply_observer(
            sync::ISyncApplyObserver* observer);

        /// \brief Registers a non-owning sync apply observer for named DBIs.
        /// \details The observer is called only when a committed sync apply
        /// changed at least one name in \p dbi_names. Names are copied when
        /// registered. This filters callback delivery only; it does not filter
        /// capture, delivery, or remote apply.
        /// \param observer Borrowed observer; keep it alive through removal and any active callback.
        /// \param dbi_names Nonempty list of DBI names to match.
        /// \return Token that can be passed to
        /// \c remove_sync_apply_observer().
        /// \throws std::invalid_argument if \p observer is null or
        /// \p dbi_names is empty.
        std::uint64_t add_sync_apply_observer_for_dbis(
            sync::ISyncApplyObserver* observer,
            const std::vector<std::string>& dbi_names);

        /// \brief Removes a previously registered sync apply observer.
        /// \details When this returns \c true, no callback for \p token is
        /// still running or will start later. If this is called from that
        /// observer's own callback, it waits for other in-flight callbacks for
        /// the same token but not for the current callback.
        /// \param token Value returned by the registration call on this connection.
        /// \return true when a matching registration was removed.
        bool remove_sync_apply_observer(std::uint64_t token);
#       endif

        /// \brief Copies the whole MDBX environment to a file or directory path.
        /// \param path Destination path. The target must not already exist;
        ///        the caller is responsible for removing a stale target before
        ///        invoking this method.
        /// \param options Backup behavior; see \ref BackupOptions.
        /// \throws MdbxException on any MDBX error.
        /// \warning Copies the entire environment, not a single logical table.
        /// \warning Do not call concurrently with \c configure(), \c connect(),
        ///          \c disconnect(), or destruction. Do not call while shutdown
        ///          has been requested.
        /// \note The backup may be performed while readers exist, but a long
        ///       backup keeps an MVCC snapshot alive and may delay page reuse.
        ///       Use \c BackupOptions::throttle_mvcc to mitigate this.
        /// \note Holds the connection mutex for the duration of the copy.
        ///       Existing raw MDBX transactions may continue, but new
        ///       \c Connection::transaction(), \c Connection::begin(), and
        ///       other state-mutating calls are blocked until backup completes.
        void backup_to(const std::string& path, const BackupOptions& options = BackupOptions());

        /// \brief Flushes the environment to disk.
        /// \param force When \c true forces a synchronous durable flush.
        /// \param nonblock When \c true returns immediately if a flush is
        ///        already in progress on another thread.
        /// \throws MdbxException on any MDBX error.
        /// \warning Not valid for read-only connections; MDBX may return
        ///          \c MDBX_EACCES.
        /// \note Durability flush is not database replication; see
        ///       \c sync.hpp for changelog-based replication.
        void sync_to_disk(bool force = true, bool nonblock = false);

    private:
        friend class BaseTable;
        friend class Transaction;
        template<class, class, class> friend class KeyValueTable;

        // Non-owning evidence of the built-in comparator, not a DBI registry
        // that creates, closes or extends the lifetime of native handles.
        // The creator identifies proof awaiting a native writer outcome.
        struct Binding {
            MDBX_dbi dbi = 0;
            MDBX_db_flags_t flags = MDBX_DB_DEFAULTS;
            std::uint64_t creator = 0;
        };
        std::mutex m_binding_mutex;
        std::condition_variable m_binding_cv;
        std::unordered_map<std::string, Binding> m_bindings;
        TableOpenStatus bind_table(const std::string& name, const Transaction& txn,
                                   MDBX_db_flags_t flags, bool strict, MDBX_dbi& dbi,
                                   bool* builtin = nullptr);
        TableOpenStatus bind_table(const std::string& name, MDBX_txn* txn, std::uint64_t activation,
                                   bool* pending, MDBX_db_flags_t flags, bool strict, MDBX_dbi& dbi,
                                   bool* builtin = nullptr);
        void on_bindings_finished(std::uint64_t creator, bool committed) noexcept override;

        detail::storage_v1::Catalog m_catalog;
        bool m_storage_mode_set = false;
        bool m_checked_connection = false;
        std::atomic<bool> m_checked_open{false};
        static detail::storage_v1::Catalog open_catalog(
            MDBX_env* env, StorageMode mode, const V101Inventory* adoption);
        detail::storage_v1::Association bind_checked_map(
            const std::string& name, const Transaction& txn, MDBX_db_flags_t flags,
            const detail::storage_v1::MapFormat& format, bool create_only, MDBX_dbi& dbi);

        // A DBI number (even the environment address) can be reused after close.
        // Shutdown can retire the generation before automatic transaction admission.
        std::atomic<std::uint64_t> m_environment_generation{1};
        std::uint64_t environment_generation() const noexcept {
            return m_environment_generation.load(std::memory_order_relaxed);
        }
        void require_table_generation(std::uint64_t generation) const {
            if (generation != environment_generation()) {
                throw std::invalid_argument("Stale table binding; reopen the table after disconnect");
            }
        }
        void reserve_writer_restart(std::uint64_t generation) override;
        MDBX_env* reserve_transaction(std::uint64_t generation = 0,
                                      bool replace_manual = false);

        MDBX_env *m_env = nullptr;          ///< Pointer to the MDBX environment handle.
        mutable std::mutex m_mdbx_mutex;    ///< Protects lifecycle state and manual transaction map.
        // Checked setup owns a private handle. Serialize lifecycle changes
        // without holding the admission mutex over native writer acquisition.
        bool m_opening_catalog = false;
        std::condition_variable m_open_completed;
        std::unique_lock<std::mutex> lifecycle_lock();
        std::unordered_map<std::thread::id, std::shared_ptr<Transaction>> m_transactions;
        bool m_shutdown_requested = false;  ///< Rejects new transactions during coordinated shutdown.

        void erase_manual_transaction_if_current(
            const std::thread::id& tid,
            const std::shared_ptr<Transaction>& txn);
        void on_read_reset(const Transaction* guard) override;
#       if __cplusplus >= 201703L
        using config_t = std::optional<Config>;
#       else
        using config_t = std::unique_ptr<Config>;
#       endif
        config_t m_config;                  ///< Database configuration object.

        // The isolated Ordered profile owns the only connection and never
        // creates a missing restore target while checking it.
        enum class OpenPolicy { Default, Exclusive, ExistingExclusive };
        void initialize(std::unique_lock<std::mutex>& lock, const V101Inventory* adoption = nullptr,
                        OpenPolicy policy = OpenPolicy::Default);
        
        /// \brief Close under the lifecycle lock. Only MDBX_BUSY retains the handle.
        int cleanup();

        /// \brief Marks the connection as shutting down.
        /// \return true if the connection is open and needs waiting/closing.
        bool request_shutdown();

        /// \brief Initializes and opens the MDBX environment.
        void db_init(MDBX_env*& env, OpenPolicy policy);

#       if MDBXC_SYNC_ENABLED
        std::uint64_t sync_capture_token() const;
        bool restore_sync_capture_if_current(sync::ISyncCaptureSink* expected_sink,
                                             std::uint64_t expected_token,
                                             sync::ISyncCaptureSink* restore_sink,
                                             std::uint64_t restore_token);
        void mark_sync_capture_failed(MDBX_txn* txn) noexcept;
        bool sync_capture_failed(MDBX_txn* txn) const noexcept;
        void clear_sync_capture_failed(MDBX_txn* txn) noexcept;
        enum class SuppressionKind { Raw, LogicalApply };
        struct Suppression {
            MDBX_txn* txn;
            const void* owner;
            SuppressionKind kind;
            bool managed;
        };
        void begin_suppression(MDBX_txn* txn, const void* owner, SuppressionKind kind);
        void end_suppression(const void* owner) noexcept;
        void retire_suppressions(MDBX_txn* txn) noexcept;
        bool suppressed(MDBX_txn* txn, SuppressionKind kind) const;
        bool sync_capture_suppressed(MDBX_txn* txn) const;
        void ensure_sync_capture_txn_supported(MDBX_txn* txn,
                                               const char* context) const;
        void ensure_sync_dbi_external_txn_supported(
            MDBX_txn* txn,
            const std::string& dbi_name,
            const char* context) const;
        bool is_sync_versioned_dbi(MDBX_txn* txn,
                                   const std::string& dbi_name) const;
        bool is_sync_logical_dbi(MDBX_txn* txn,
                                 const std::string& dbi_name) const;
        bool selective_scope_writer_for_dbi(
            MDBX_txn* txn, const std::string& dbi_name,
            sync::NodeId& designated_writer_origin) const;
        void validate_sync_dbi_write(MDBX_txn* txn,
                                     const std::string& dbi_name,
                                     sync::ChangeOpType op_type);
        void attach_logical_dbi_capture(
            const std::shared_ptr<sync::ILogicalDbiCapture>& capture);
        std::shared_ptr<sync::ILogicalDbiCapture> logical_dbi_capture_for(
            MDBX_txn* txn, const std::string& dbi_name) const;
        void record_logical_dbi_insert(MDBX_txn* txn,
                                       const std::string& dbi_name,
                                       const void* key,
                                       const void* value);
        void record_logical_dbi_erase_key(MDBX_txn* txn,
                                          const std::string& dbi_name,
                                          const void* key);
        void record_logical_dbi_erase_all_values(MDBX_txn* txn,
                                                 const std::string& dbi_name,
                                                 const void* key,
                                                 const void* value);
        void record_logical_dbi_erase_one_value(MDBX_txn* txn,
                                                const std::string& dbi_name,
                                                const void* key,
                                                const void* value);
        void record_logical_dbi_clear(MDBX_txn* txn,
                                      const std::string& dbi_name);
        void ensure_logical_dbi_operation_supported(
            MDBX_txn* txn, const std::string& dbi_name,
            const char* operation) const;
        template<class Visit>
        void visit_logical_captures(Visit visit);
        class LogicalDbiApplySuppressionScope {
        public:
            LogicalDbiApplySuppressionScope(Connection& connection,
                                             MDBX_txn* txn);
            ~LogicalDbiApplySuppressionScope() noexcept;

            LogicalDbiApplySuppressionScope(
                const LogicalDbiApplySuppressionScope&) = delete;
            LogicalDbiApplySuppressionScope& operator=(
                const LogicalDbiApplySuppressionScope&) = delete;

        private:
            Connection* m_connection;
        };
        bool logical_dbi_apply_suppressed(MDBX_txn* txn) const;
        struct SyncApplyObserverState;

        struct SyncApplyObserverCallback {
            std::shared_ptr<SyncApplyObserverState> state;
            sync::ISyncApplyObserver* observer;
        };

        struct SyncApplyNotification {
            std::uint64_t generation = 0;
            std::size_t applied_batches = 0;
            std::size_t applied_ops = 0;
            std::vector<std::string> affected_dbi_names;
            std::vector<SyncApplyObserverCallback> callbacks;
        };

        SyncApplyNotification mark_sync_apply_committed(
            std::size_t applied_batches,
            std::size_t applied_ops,
            const std::vector<std::string>& affected_dbi_names);
        void notify_sync_apply_observers(
            const SyncApplyNotification& notification) noexcept;
        void begin_sync_apply_observer_callback(
            const std::shared_ptr<SyncApplyObserverState>& state);
        void finish_sync_apply_observer_callback(
            const std::shared_ptr<SyncApplyObserverState>& state);
        std::uint64_t add_sync_apply_observer_impl(
            sync::ISyncApplyObserver* observer,
            const std::vector<std::string>* dbi_names);
        static bool sync_apply_observer_matches_dbi_names(
            const SyncApplyObserverState& state,
            const std::vector<std::string>& affected_dbi_names);

        friend class sync::SyncEngine;
        friend class sync::verified::Node;
        friend class sync::ThreadLocalChangeAccumulator;
        void require_unchecked_sync();
        friend class sync::VectorStoreLogicalAdapter;
        friend class VectorStore;
        int open_sync_user_dbi(MDBX_txn* txn, const std::string& name, MDBX_db_flags_t flags,
                               MDBX_dbi& dbi, bool* builtin = nullptr);
#           if __cplusplus >= 201703L
        using SyncApplyMutex = std::shared_mutex;
        using SyncApplyReadGuard = std::shared_lock<SyncApplyMutex>;
#           else
        using SyncApplyMutex = std::mutex;
        using SyncApplyReadGuard = std::unique_lock<SyncApplyMutex>;
#           endif
        using SyncApplyWriteGuard = std::unique_lock<SyncApplyMutex>;

        SyncApplyReadGuard sync_apply_read_guard() const;
        SyncApplyWriteGuard sync_apply_write_guard() const;

        struct SyncApplyObserverState {
            std::uint64_t token;
            sync::ISyncApplyObserver* observer;
            std::size_t in_flight;
            bool removed;
            bool has_dbi_name_filter;
            std::vector<std::string> dbi_names;
            std::vector<std::thread::id> active_callback_threads;
        };

        sync::ISyncCaptureSink* m_sync_capture = nullptr;
        using LogicalDbiCaptureMap =
            std::map<std::string,
                     std::shared_ptr<sync::ILogicalDbiCapture>>;
        LogicalDbiCaptureMap m_logical_dbi_captures;
        std::uint64_t m_sync_capture_token = 0;
        std::uint64_t m_next_sync_capture_token = 0;
        MDBX_txn* m_sync_capture_failed_txn = nullptr;
        std::vector<Suppression> m_suppressions;
        mutable std::mutex m_sync_capture_failure_mutex;
        std::uint64_t m_next_sync_apply_observer_token = 0;
        std::uint64_t m_sync_apply_generation = 0;
        std::vector<std::shared_ptr<SyncApplyObserverState>> m_sync_apply_observers;
        std::condition_variable m_sync_apply_observer_cv;
        mutable SyncApplyMutex m_sync_apply_mutex;
#       endif

    }; // Connection

} // namespace mdbxc

#ifdef MDBX_CONTAINERS_HEADER_ONLY
#include "Connection.ipp"
#endif

#endif // MDBX_CONTAINERS_HEADER_COMMON_CONNECTION_HPP_INCLUDED
