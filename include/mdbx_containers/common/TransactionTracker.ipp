namespace mdbxc {

#if MDBXC_SYNC_ENABLED && defined(MDBXC_TEST_INJECT_TRANSACTION_COMMIT_FAILURE)
    namespace detail {
        using WriterWaitHook = void (*)();
        inline WriterWaitHook& writer_wait_hook_for_test() {
            static WriterWaitHook notify = nullptr;
            return notify;
        }
    } // namespace detail
#endif

    inline void TransactionTracker::bind_txn(MDBX_txn* txn, bool writable) {
        std::unique_lock<std::mutex> lock(m_mutex);
        const auto tid = std::this_thread::get_id();
#       if MDBXC_SYNC_ENABLED
        if (writable && m_bound_writer) {
            if (m_thread_txns.find(tid) != m_thread_txns.end()) {
                throw std::logic_error("Cannot wait for this thread's own writer");
            }
#           if defined(MDBXC_TEST_INJECT_TRANSACTION_COMMIT_FAILURE)
            if (detail::writer_wait_hook_for_test()) detail::writer_wait_hook_for_test()();
#           endif
            // MDBX has admitted the next writer, but on_discard() on the
            // previous thread may still clear pending events by native address.
            m_txn_cv.wait(lock, [this]() { return !m_bound_writer; });
        }
#       else
        (void)writable;
#       endif
        m_thread_txns[tid] = txn;
#       if MDBXC_SYNC_ENABLED
        if (writable) m_bound_writer = txn;
#       endif
    }

    inline void TransactionTracker::register_txn_handle() {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::thread::id tid = std::this_thread::get_id();
        std::unordered_map<std::thread::id, std::size_t>::iterator it =
            m_thread_txn_handle_counts.find(tid);
        if (it == m_thread_txn_handle_counts.end()) {
            it = m_thread_txn_handle_counts.insert(
                std::unordered_map<std::thread::id, std::size_t>::value_type(
                    tid, std::size_t(0))).first;
        }
        ++m_open_txn_handles;
        ++it->second;
    }

    inline void TransactionTracker::unregister_txn_handle() {
        bool empty = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_open_txn_handles > 0) {
                --m_open_txn_handles;
            }
            auto it = m_thread_txn_handle_counts.find(std::this_thread::get_id());
            if (it != m_thread_txn_handle_counts.end()) {
                if (it->second > 1) {
                    --it->second;
                } else {
                    m_thread_txn_handle_counts.erase(it);
                }
            }
            empty = (m_open_txn_handles == 0);
        }
        if (empty) {
            m_txn_cv.notify_all();
        }
    }

#if MDBXC_SYNC_ENABLED
    inline bool TransactionTracker::managed_binding_owner(MDBX_txn* txn, WriterBindings*& writer) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_thread_txns.find(std::this_thread::get_id());
        if (!txn || it == m_thread_txns.end() || it->second != txn) return false;
        writer = m_bound_writer == txn ? &m_writer_bindings : nullptr;
        return true;
    }

    inline void TransactionTracker::retire_writer(MDBX_txn* txn) noexcept {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_thread_txns.find(std::this_thread::get_id());
        if (it != m_thread_txns.end() && it->second == txn && m_bound_writer == txn) {
            // Keep the thread reservation so re-entry fails before native begin.
            it->second = nullptr;
        }
    }
#endif

    inline void TransactionTracker::unbind_txn(MDBX_txn* expected_txn) {
        bool erased = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            auto it = m_thread_txns.find(std::this_thread::get_id());
            if (it != m_thread_txns.end()) {
                bool matches = it->second == expected_txn;
#               if MDBXC_SYNC_ENABLED
                if (!it->second) matches = m_bound_writer == expected_txn;
                if (matches && m_bound_writer == expected_txn) {
                    m_writer_bindings = WriterBindings{};
                    m_bound_writer = nullptr;
                }
#               endif
                if (!matches) return;
                m_thread_txns.erase(it);
                erased = true;
            }
        }
        if (erased) {
            m_txn_cv.notify_all();
        }
    }

    inline MDBX_txn* TransactionTracker::thread_txn() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_thread_txns.find(std::this_thread::get_id());
        return (it != m_thread_txns.end()) ? it->second : nullptr;
    }

    inline bool TransactionTracker::current_thread_has_txn() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_thread_txns.find(std::this_thread::get_id()) != m_thread_txns.end();
    }

    inline bool TransactionTracker::current_thread_has_txn_handle() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_thread_txn_handle_counts.find(std::this_thread::get_id()) !=
               m_thread_txn_handle_counts.end();
    }

    inline bool TransactionTracker::has_txn_handles() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_open_txn_handles != 0;
    }

    inline void TransactionTracker::wait_for_no_txn_handles() const {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_txn_cv.wait(lock, [this]() {
            return m_open_txn_handles == 0;
        });
    }

} // namespace mdbxc
