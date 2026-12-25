#pragma once
#ifndef MDBX_CONTAINERS_HEADER_COMMON_TRANSACTION_TRACKER_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_COMMON_TRANSACTION_TRACKER_HPP_INCLUDED

/// \file TransactionTracker.hpp
/// \brief Tracks MDBX transactions per thread for reuse and cleanup.

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifndef MDBXC_SYNC_ENABLED
#define MDBXC_SYNC_ENABLED 0
#endif

#if MDBXC_SYNC_ENABLED
#include <mdbx.h>
#include <stdexcept>
#endif

namespace mdbxc {

    class Transaction;

    /// \class TransactionTracker
    /// \ingroup mdbxc_core
    /// \brief Associates MDBX transactions with threads.
    ///
    /// Manages a map from thread IDs to MDBX transaction pointers,
    /// allowing reuse and cleanup of transactions for specific threads.
    ///
    /// \thread_safety Internally synchronized only for registry access. This
    /// class does not make `MDBX_txn*` handles safe to use from another thread.
    class TransactionTracker {
        friend class Transaction;
    protected:

        /// \brief Registers a transaction for a specific thread.
        /// \param txn Pointer to the MDBX transaction.
        /// \param writable Keep managed writers mutually exclusive through discard.
        void bind_txn(MDBX_txn* txn, bool writable = false);

        /// \brief Reserves tracking for an opening or newly created transaction handle.
        /// \details A reservation made before \c mdbx_txn_begin() keeps
        /// coordinated shutdown from closing the environment while the native
        /// begin call waits for a writer slot.
        void register_txn_handle();

        // A completed writer has released its slot. A managed tracker must
        // re-admit it under the lifecycle lock before native begin can wait.
        virtual void reserve_writer_restart(std::uint64_t) {
            register_txn_handle();
        }

        /// \brief Unregisters a closed MDBX transaction handle.
        void unregister_txn_handle();

        /// \brief Unregisters the expected transaction for the current thread.
        /// \param expected_txn Transaction pointer that must match the current
        ///        thread's registered transaction.
        void unbind_txn(MDBX_txn* expected_txn);

        /// \brief Retrieves the transaction associated with the current thread.
        /// \return Pointer to the MDBX transaction, or nullptr if not found.
        MDBX_txn* thread_txn() const;

        /// \brief Checks whether the current thread owns an active transaction.
        /// \return true if a transaction is registered for this thread.
        bool current_thread_has_txn() const;

        /// \brief Checks whether the current thread owns any transaction handle.
        /// \return true if this thread owns an MDBX transaction handle.
        bool current_thread_has_txn_handle() const;

        /// \brief Checks whether any MDBX transaction handle is still open.
        /// \return true if any transaction handle is still open.
        bool has_txn_handles() const;

        /// \brief Waits until no transaction handle is open.
        void wait_for_no_txn_handles() const;

        /// \brief Waits for transaction handles to close.
        /// \return true if there are no open transaction handles, false on timeout.
        template<class Rep, class Period>
        bool wait_for_no_txn_handles_for(
            const std::chrono::duration<Rep, Period>& timeout) const {
            std::unique_lock<std::mutex> lock(m_mutex);
            return m_txn_cv.wait_for(lock, timeout, [this]() {
                return m_open_txn_handles == 0;
            });
        }
        
        virtual ~TransactionTracker() = default;

        // A reset reader keeps its native handle for reuse. A manual guard
        // must not stay alive solely through the connection after direct reset.
        virtual void on_read_reset(const Transaction*) {}

        /// \brief Publish or discard local binding provenance after native table creation.
        virtual void on_bindings_finished(std::uint64_t, bool) noexcept {}

#       if MDBXC_SYNC_ENABLED
        // Only the owning thread can borrow this slot, until unbind_txn().
        // A managed writer can reach sync through a bare MDBX_txn* even
        // after its Transaction guard has moved.
        struct WriterBindings {
            std::uint64_t activation = 0;
            bool pending = false;
        };
        bool managed_binding_owner(MDBX_txn* txn, WriterBindings*& writer);

        /// \brief Pre-commit hook for sync capture.
        /// \details Called by \c Transaction::commit before \c mdbx_txn_commit
        /// for write transactions. Default is no-op; \c Connection overrides.
        virtual void on_pre_commit(MDBX_txn* txn) noexcept(false) {
            (void)txn;
        }

        /// \brief Discard hook for sync capture.
        /// \details Called before abort in \c Transaction::release, after
        /// explicit rollback consumes a writer, or after a terminal native
        /// commit error. \p txn is an opaque identity
        /// token only; implementations must not dereference it or pass it to
        /// MDBX. Default is no-op; \c Connection forwards to the attached
        /// \c ISyncCaptureSink.
        virtual void on_discard(MDBX_txn* txn) noexcept {
            (void)txn;
        }
#       endif

    private:
#       if MDBXC_SYNC_ENABLED
        /// Hide a consumed native handle while its capture discard is running.
        void retire_writer(MDBX_txn* txn) noexcept;

        // One managed writer per Connection. Native commit can release this
        // address before the old writer's capture discard has completed.
        MDBX_txn* m_bound_writer = nullptr;
        WriterBindings m_writer_bindings;
#       endif
        mutable std::mutex m_mutex;  ///< Protects access to m_thread_txns.
        mutable std::condition_variable m_txn_cv; ///< Notifies waiters when transactions end.
        std::unordered_map<std::thread::id, MDBX_txn*> m_thread_txns; ///< Map of thread IDs to transaction pointers.
        std::unordered_map<std::thread::id, std::size_t> m_thread_txn_handle_counts; ///< Open transaction handles per thread.
        std::size_t m_open_txn_handles = 0; ///< Total number of open transaction handles.
    };

} // namespace mdbxc

#ifdef MDBX_CONTAINERS_HEADER_ONLY
#include "TransactionTracker.ipp"
#endif

#endif // MDBX_CONTAINERS_HEADER_COMMON_TRANSACTION_TRACKER_HPP_INCLUDED
