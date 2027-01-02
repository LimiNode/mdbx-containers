#pragma once
#ifndef MDBX_CONTAINERS_HEADER_COMMON_TRANSACTION_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_COMMON_TRANSACTION_HPP_INCLUDED

/// \file Transaction.hpp
/// \brief Declares the Transaction class, a wrapper for managing MDBX transactions.

#include "TransactionTracker.hpp"
#include <atomic>
#include <cstdint>

namespace mdbxc {
    
    /// \enum TransactionMode
    /// \brief Specifies the access mode of a transaction.
    ///
    /// Defines whether the transaction is read-only or writable.
    enum class TransactionMode {
        READ_ONLY,  ///< Read-only transaction (no write operations allowed).
        WRITABLE    ///< Writable transaction (allows inserts, updates, deletes).
    };

    /// Opaque local guard activation. A value-initialized ID is inactive.
    enum class TransactionActivationId : std::uint64_t { Inactive = 0 };

    /// \class Transaction
    /// \ingroup mdbxc_core
    /// \brief Manages MDBX transactions with automatic cleanup and error handling.
    ///
    /// Supports both read-only and writable modes. Provides methods for beginning,
    /// committing, and rolling back transactions, with integration of MDBX-specific behavior.
    ///
    /// \thread_safety Not thread-safe. A transaction and its MDBX cursors belong
    /// to the thread that created or currently owns the guard. Do not use,
    /// commit, roll back, destroy, or move it for use by another thread.
    ///
    /// \note mdbx-containers does not enable `MDBX_NOSTICKYTHREADS`; follow the
    /// default MDBX transaction ownership rules.
    /// \see https://libmdbx.dqdkfa.ru/group__c__transactions.html
    class Transaction {
        friend class Connection;
    public:

        /// \brief Destructor that safely releases the transaction handle.
        ///
        /// If the guard still owns an MDBX transaction handle, the handle is
        /// aborted/released.
        ///
        /// \warning Must run on the same thread that owns the transaction.
        virtual ~Transaction();

        /// \brief Starts the transaction.
        ///
        /// For read-only transactions, renews this guard's reset handle when
        /// available. For writable transactions, begins a new transaction using
        /// the MDBX environment.
        ///
        /// Already active guards retain their current activation.
        /// A completed managed writer can restart only on its original open environment.
        /// \throws std::invalid_argument on a managed writer from a closed environment.
        /// \throws std::logic_error on a moved-from guard or a writer restart during shutdown.
        /// \throws MdbxException if native begin or renew fails.
        /// \throws std::overflow_error on local activation ID exhaustion.
        /// \warning The started MDBX transaction is owned by the calling thread.
        void begin();

        /// \brief Commits the transaction.
        ///
        /// For read-only transactions, resets the handle for reuse.
        /// For writable transactions, commits the changes and closes the handle.
        ///
        /// \throws MdbxException if no transaction is active or commit/reset fails.
        /// \warning Must be called on the owning thread.
        void commit();

        /// \brief Rolls back the transaction.
        ///
        /// For read-only transactions, resets the handle.
        /// For writable transactions, aborts the transaction.
        ///
        /// \throws MdbxException if no transaction is active or rollback/reset fails.
        /// \warning Must be called on the owning thread.
        void rollback();

        /// \brief Mark the active local writer abort-only after an application failure.
        /// \details Retains the handle and locks until rollback or destruction.
        /// A broken transaction cannot be used for reads, writes or a successful commit.
        /// \throws std::logic_error for a reader, inactive/foreign guard, or mapped read.
        void mark_uncommittable();

        /// \brief Returns the internal MDBX transaction handle.
        /// \return Raw pointer (also retained across read reset), or nullptr.
        /// \warning Keep on the owning thread. Never reset, renew or end it directly.
        MDBX_txn *handle() const noexcept;

        /// \brief Local identity of this uninterrupted activation, not a snapshot or sync ID.
        /// \return The current activation ID, or Inactive after completion or reset.
        TransactionActivationId activation_id() const noexcept { return m_activation; }

        /// \brief Test a saved ID on the owning thread. Move transfers the active ID.
        /// \param expected Activation previously saved from this guard or its move source.
        /// \return True only for the same non-inactive ID; this does not check native usability.
        bool is_active(TransactionActivationId expected) const noexcept {
            return expected != TransactionActivationId::Inactive && expected == m_activation;
        }

        /// \brief Configured access mode, also retained across reset. Not proof of activity.
        /// \return The configured read-only or writable mode.
        TransactionMode mode() const noexcept { return m_mode; }

        /// \brief True for an active, usable guard registered on the calling thread.
        /// No native access on a different thread. Requires a stable guard and tracker;
        /// does not synchronize concurrent use or permit cross-thread transfer.
        /// \return False for an inactive, unusable or foreign-thread transaction.
        bool is_active_on_this_thread() const;

        /// \brief Native snapshot (or write transaction) number, zero if unusable here.
        /// Different activations can observe the same snapshot.
        /// \return The native transaction ID when usable on the caller's thread, otherwise zero.
        std::uint64_t snapshot_id() const;
        
        /// \brief Constructs a new transaction object.
        /// \param registry Transaction tracker used to associate the
        ///        transaction with the current thread.
        /// \param env Pointer to the MDBX environment handle.
        /// \param mode Access mode of the transaction.
        Transaction(TransactionTracker* registry,
                    MDBX_env* env,
                    TransactionMode mode);
        
        /// \brief Move-constructs a transaction guard, transferring ownership.
        /// \param other Source transaction guard.
        /// \warning Transfer only within the owning thread. Moving a live
        /// transaction for use by another thread violates MDBX rules.
        Transaction(Transaction&& other) noexcept;

        /// \brief Move-assigns a transaction guard, transferring ownership.
        /// \param other Source transaction guard.
        /// \return Reference to this transaction.
        /// \warning Transfer only within the owning thread. Moving a live
        /// transaction for use by another thread violates MDBX rules.
        Transaction& operator=(Transaction&& other) noexcept;
        
    private:

        Transaction(const Transaction&) = delete;
        Transaction& operator=(const Transaction&) = delete;

        TransactionTracker* m_registry = nullptr;
        MDBX_env*       m_env = nullptr;            ///< Pointer to the MDBX environment handle.
        MDBX_txn*       m_txn = nullptr;            ///< MDBX transaction handle.
        TransactionMode m_mode = TransactionMode::WRITABLE; ///< Current transaction mode.
        TransactionActivationId m_activation = TransactionActivationId::Inactive;
#       if !MDBXC_SYNC_ENABLED
        mutable bool m_pending_bindings = false;
#       endif
        // Sync can also bind by native handle. Share the existing writer
        // slot until commit/discard; without sync the guard owns this bit.
        bool& pending_writer_bindings() const noexcept {
#           if MDBXC_SYNC_ENABLED
            return m_registry->m_writer_bindings.pending;
#           else
            return m_pending_bindings;
#           endif
        }
        void finish_bindings(bool committed) noexcept {
            if (m_mode != TransactionMode::WRITABLE || m_activation == TransactionActivationId::Inactive ||
                !pending_writer_bindings()) return;
            pending_writer_bindings() = false;
            m_registry->on_bindings_finished(static_cast<std::uint64_t>(m_activation), committed);
        }
        bool            m_handle_registered = false; ///< Tracker owns a live or opening handle slot.
        std::uint64_t   m_generation = 0; ///< Original managed environment; zero for raw trackers.

        Transaction(TransactionTracker* registry,
                    MDBX_env* env,
                    TransactionMode mode,
                    std::uint64_t generation);

        /// \brief Retires a consumed writer before reporting any native error.
        /// \param discard Drop pending capture before admitting another writer.
        void finish_writer(bool discard) noexcept;

        /// \brief Releases any owned transaction without throwing.
        void release() noexcept;

        /// \brief Transfers ownership from another transaction object.
        void move_from(Transaction& other) noexcept;

        /// \brief Best-effort unbind of a transaction from the tracker.
        /// Never throws; asserts in debug if the tracker call fails.
        void safe_unbind_txn(TransactionTracker* registry, MDBX_txn* txn) noexcept;

        /// \brief Best-effort unregister of a transaction handle from the tracker.
        /// Never throws; asserts in debug if the tracker call fails.
        void safe_unregister_txn_handle(TransactionTracker* registry) noexcept;
    }; // Transaction

}; // namespace mdbxc

#ifdef MDBX_CONTAINERS_HEADER_ONLY
#include "Transaction.ipp"
#endif

#endif // MDBX_CONTAINERS_HEADER_COMMON_TRANSACTION_HPP_INCLUDED
