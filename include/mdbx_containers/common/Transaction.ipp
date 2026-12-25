namespace mdbxc {

    namespace detail {
        // One counter per linked implementation, shared across TUs, guards
        // and environments. It orders no user data. Never wrap into reuse.
        inline TransactionActivationId next_transaction_activation() {
            static std::atomic<std::uint64_t> last(0);
            std::uint64_t current = last.load(std::memory_order_relaxed);
            do {
                if (current == UINT64_MAX) {
                    throw std::overflow_error("Transaction activation IDs exhausted");
                }
            } while (!last.compare_exchange_weak(current, current + 1, std::memory_order_relaxed));
            return static_cast<TransactionActivationId>(current + 1);
        }
    } // namespace detail

#if defined(MDBXC_TEST_INJECT_TRANSACTION_COMMIT_FAILURE)
    namespace detail {

        inline int& injected_transaction_abort_result_for_test() {
            static int result = MDBX_SUCCESS;
            return result;
        }

        // Report a terminal failure only after a real abort consumed the handle.
        inline void fail_next_transaction_abort_for_test(int result) {
            assert(result != MDBX_SUCCESS && result != MDBX_THREAD_MISMATCH);
            injected_transaction_abort_result_for_test() = result;
        }

        inline int& injected_transaction_commit_result_for_test() {
            static int result = MDBX_SUCCESS;
            return result;
        }

        /// Test-only seam for exercising the post-native-commit error path.
        inline void fail_next_transaction_commit_for_test(int result) {
            assert(result != MDBX_SUCCESS &&
                   result != MDBX_THREAD_MISMATCH &&
                   "The injected commit result must terminate the transaction");
            injected_transaction_commit_result_for_test() = result;
        }

        inline int take_injected_transaction_commit_result_for_test() {
            int& result = injected_transaction_commit_result_for_test();
            const int injected = result;
            result = MDBX_SUCCESS;
            return injected;
        }
    } // namespace detail
#endif

    inline Transaction::Transaction(TransactionTracker* registry, MDBX_env* env, TransactionMode mode)
        : m_registry(registry), m_env(env), m_mode(mode) {
        begin();
    }

    inline Transaction::Transaction(TransactionTracker* registry,
                                    MDBX_env* env,
                                    TransactionMode mode,
                                    std::uint64_t generation)
        : m_registry(registry), m_env(env), m_mode(mode),
          m_handle_registered(true), m_generation(generation) {
        begin();
    }

    inline Transaction::Transaction(Transaction&& other) noexcept {
        move_from(other);
    }

    inline Transaction& Transaction::operator=(Transaction&& other) noexcept {
        if (this != &other) {
            release();
            move_from(other);
        }
        return *this;
    }

    inline Transaction::~Transaction() {
        release();
    }

    inline void Transaction::safe_unbind_txn(TransactionTracker* registry, MDBX_txn* txn) noexcept {
        if (!registry || !txn) return;
        try {
            registry->unbind_txn(txn);
        } catch (...) {
            assert(!"TransactionTracker::unbind_txn() failed during Transaction cleanup");
        }
    }

    inline void Transaction::safe_unregister_txn_handle(TransactionTracker* registry) noexcept {
        if (!registry) return;
        try {
            registry->unregister_txn_handle();
        } catch (...) {
            assert(!"TransactionTracker::unregister_txn_handle() failed during Transaction cleanup");
        }
    }

    inline void Transaction::release() noexcept {
        finish_bindings(false);
        TransactionTracker* registry = m_registry;
        MDBX_txn* txn = m_txn;
        const TransactionMode mode = m_mode;
        const bool was_started = m_activation != TransactionActivationId::Inactive;
        const bool handle_registered = m_handle_registered;

        m_registry = nullptr;
        m_env = nullptr;
        m_txn = nullptr;
        m_activation = TransactionActivationId::Inactive;
        m_handle_registered = false;

#       if MDBXC_SYNC_ENABLED
        if (registry && txn && was_started && mode == TransactionMode::WRITABLE) {
            registry->on_discard(txn);
        }
#       endif

        if (txn) {
            const int rc = mdbx_txn_abort(txn);
            assert((rc == MDBX_SUCCESS || rc == MDBX_THREAD_MISMATCH) &&
                   "mdbx_txn_abort() failed in Transaction::release()");
            (void)rc;
        }

        if (registry && txn && was_started) {
            safe_unbind_txn(registry, txn);
        }

        if (registry && handle_registered) {
            safe_unregister_txn_handle(registry);
        }
    }

    inline void Transaction::move_from(Transaction& other) noexcept {
        m_registry = other.m_registry;
        m_env = other.m_env;
        m_txn = other.m_txn;
        m_mode = other.m_mode;
        m_activation = other.m_activation;
#       if !MDBXC_SYNC_ENABLED
        m_pending_bindings = other.m_pending_bindings;
        other.m_pending_bindings = false;
#       endif
        m_handle_registered = other.m_handle_registered;
        m_generation = other.m_generation;

        other.m_registry = nullptr;
        other.m_env = nullptr;
        other.m_txn = nullptr;
        other.m_activation = TransactionActivationId::Inactive;
        other.m_handle_registered = false;
    }

    inline void Transaction::begin() {
        if (m_activation != TransactionActivationId::Inactive) return;
        if (!m_registry) throw std::logic_error("Cannot begin a moved-from transaction");
        bool new_handle = false;
        // A managed writer needs a fresh reservation on restart. A reset
        // reader already holds its slot; raw trackers retain native ownership.
        if (!m_handle_registered && m_generation) {
            m_registry->reserve_writer_restart(m_generation);
            m_handle_registered = true;
        }
        bool reserved_handle = m_handle_registered && m_txn == nullptr;
#       if MDBXC_SYNC_ENABLED
        if (!reserved_handle && m_registry->current_thread_has_txn()) {
            throw std::logic_error("A transaction is already active on this thread");
        }
#       endif
        try {
            if (m_txn && m_mode == TransactionMode::READ_ONLY) {
                check_mdbx(mdbx_txn_renew(m_txn),
                           "Failed to renew transaction");
            } else {
                MDBX_txn_flags_t flags =
                    (m_mode == TransactionMode::READ_ONLY)
                        ? MDBX_TXN_RDONLY
                        : MDBX_TXN_READWRITE;
                check_mdbx(mdbx_txn_begin(m_env, nullptr, flags, &m_txn),
                           "Failed to begin transaction");
                new_handle = true;
            }
            if (new_handle && !m_handle_registered) {
                m_registry->register_txn_handle();
                m_handle_registered = true;
                reserved_handle = true;
            }
            const auto activation = detail::next_transaction_activation();
            m_registry->bind_txn(m_txn, m_mode == TransactionMode::WRITABLE);
#           if MDBXC_SYNC_ENABLED
            if (m_mode == TransactionMode::WRITABLE) {
                m_registry->m_writer_bindings.activation = static_cast<std::uint64_t>(activation);
            }
#           endif
            m_activation = activation;
        } catch (...) {
            if (new_handle && m_txn) {
                mdbx_txn_abort(m_txn);
                m_txn = nullptr;
            } else if (m_txn && m_mode == TransactionMode::READ_ONLY) {
                mdbx_txn_reset(m_txn);
            }
            if (reserved_handle) {
                m_registry->unregister_txn_handle();
                m_handle_registered = false;
            }
            throw;
        }
    }

    inline void Transaction::finish_writer(bool discard) noexcept {
        // A terminal result consumes the handle even on error. Keep its slot
        // reserved through discard, but never expose the old activation again.
        finish_bindings(!discard);
        MDBX_txn* txn = m_txn;
        m_txn = nullptr;
        m_activation = TransactionActivationId::Inactive;
        m_handle_registered = false;

#       if MDBXC_SYNC_ENABLED
        if (discard) {
            m_registry->retire_writer(txn);
            m_registry->on_discard(txn);
        }
#       else
        (void)discard;
#       endif
        safe_unbind_txn(m_registry, txn);
        safe_unregister_txn_handle(m_registry);
    }

    inline void Transaction::mark_uncommittable() {
        detail::reject_mapped_read_reentry();
        if (m_mode != TransactionMode::WRITABLE || !is_active_on_this_thread()) {
            throw std::logic_error("An active local writer is required");
        }
        check_mdbx(mdbx_txn_break(m_txn), "Mark writable transaction abort-only");
    }

    inline void Transaction::commit() {
        detail::reject_mapped_read_reentry();
        if (m_activation == TransactionActivationId::Inactive) throw MdbxException("No active transaction to commit.");

        switch (m_mode) {
        case TransactionMode::READ_ONLY:
        {
            MDBX_txn* txn = m_txn;
            check_mdbx(mdbx_txn_reset(txn), "Failed to reset read-only transaction");
            m_activation = TransactionActivationId::Inactive;
            safe_unbind_txn(m_registry, txn);
            m_registry->on_read_reset(this);
            break;
        }
        case TransactionMode::WRITABLE:
        {
            MDBX_txn* txn = m_txn;

            // A foreign caller must not flush or retire the owner's capture.
            if (m_registry->thread_txn() != txn) {
                check_mdbx(MDBX_THREAD_MISMATCH, "Failed to commit writable transaction");
            }
#           if MDBXC_SYNC_ENABLED
            // Pre-commit hook for changelog capture.
            // Runs inside the write transaction, before mdbx_txn_commit. 
            // MdbxException raised here aborts the commit so 
            // user-visible writes and changelog rows stay atomic.
            m_registry->on_pre_commit(txn);
#           endif

            int rc = MDBX_SUCCESS;
#           if defined(MDBXC_TEST_INJECT_TRANSACTION_COMMIT_FAILURE)
            rc = detail::take_injected_transaction_commit_result_for_test();
            if (rc != MDBX_SUCCESS) {
                // MDBX commit errors consume the transaction handle. Abort the
                // injected transaction first so wrapper cleanup sees the same
                // terminated-handle lifecycle without simulating storage I/O.
                const int abort_rc = mdbx_txn_abort(txn);
                assert((abort_rc == MDBX_SUCCESS ||
                        abort_rc == MDBX_THREAD_MISMATCH) &&
                       "mdbx_txn_abort() failed in injected commit failure");
                (void)abort_rc;
            } else {
                rc = mdbx_txn_commit(txn);
            }
#           else
            rc = mdbx_txn_commit(txn);
#           endif

            if (rc == MDBX_THREAD_MISMATCH) {
                check_mdbx(rc, "Failed to commit writable transaction");
            }

            finish_writer(rc != MDBX_SUCCESS);
            check_mdbx(rc, "Failed to commit writable transaction");
            break;
        }
        };
    }

    inline void Transaction::rollback() {
        detail::reject_mapped_read_reentry();
        if (m_activation == TransactionActivationId::Inactive) throw MdbxException("No active transaction to rollback.");

        switch (m_mode) {
        case TransactionMode::READ_ONLY:
        {
            MDBX_txn* txn = m_txn;
            const int rc = mdbx_txn_reset(txn);

            check_mdbx(rc, "Failed to reset read-only transaction");

            m_activation = TransactionActivationId::Inactive;
            safe_unbind_txn(m_registry, txn);
            m_registry->on_read_reset(this);
            break;
        }
        case TransactionMode::WRITABLE:
        {
            MDBX_txn* txn = m_txn;

            if (m_registry->thread_txn() != txn) {
                check_mdbx(MDBX_THREAD_MISMATCH, "Failed to abort writable transaction");
            }
            int rc = mdbx_txn_abort(txn);
#           if defined(MDBXC_TEST_INJECT_TRANSACTION_COMMIT_FAILURE)
            if (rc == MDBX_SUCCESS) {
                int& injected = detail::injected_transaction_abort_result_for_test();
                rc = injected;
                injected = MDBX_SUCCESS;
            }
#           endif

            if (rc != MDBX_THREAD_MISMATCH) {
                finish_writer(true);
            }
            check_mdbx(rc, "Failed to abort writable transaction");
            break;
        }
        };
    }

    inline MDBX_txn* Transaction::handle() const noexcept {
        return m_txn;
    }

    inline bool Transaction::is_active_on_this_thread() const {
        if (m_activation == TransactionActivationId::Inactive || !m_txn ||
            !m_registry || m_registry->thread_txn() != m_txn) {
            return false;
        }
        const auto flags = mdbx_txn_flags(m_txn);
        return flags != MDBX_TXN_INVALID && !(flags & MDBX_TXN_BLOCKED) &&
               ((flags & MDBX_TXN_RDONLY) != 0) == (m_mode == TransactionMode::READ_ONLY);
    }

    inline std::uint64_t Transaction::snapshot_id() const {
        return is_active_on_this_thread() ? mdbx_txn_id(m_txn) : 0;
    }

} // namespace mdbxc
