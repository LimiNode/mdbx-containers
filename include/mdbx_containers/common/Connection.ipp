#include <string>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <cassert>
#include <cstring>

#if __cplusplus >= 201703L
# include <filesystem>
#endif

#include <mdbx.h>

#ifndef MDBX_CONTAINERS_HEADER_ONLY
#if MDBXC_SYNC_ENABLED
#include <mdbx_containers/sync/capture/ISyncCaptureSink.hpp>
#include <mdbx_containers/sync/core/SyncApplyObserver.hpp>
#endif
#endif

namespace mdbxc {

    inline Connection::Connection(const Config& config) {
        connect(config);
    }

    inline Connection::~Connection() {
#       if MDBXC_SYNC_ENABLED
        LogicalDbiCaptureMap retired_captures;
#       endif
        {
            std::lock_guard<std::mutex> locker(m_mdbx_mutex);
            assert(!has_txn_handles() &&
                   "Destroying Connection with live transaction handles");
            cleanup();
#           if MDBXC_SYNC_ENABLED
            retired_captures.swap(m_logical_dbi_captures);
#           endif
        }
    }

    inline std::shared_ptr<Connection> Connection::create(const Config& config) {
        auto conn = std::make_shared<Connection>();
        conn->connect(config);
        return conn;
    }

    inline void Connection::adopt_v101_copy(const Config& config, const V101Inventory& inventory) {
        detail::storage_v1::require(config.storage_mode == StorageMode::Checked &&
                !config.read_only && !config.writemap_mode && config.sync_durable,
                "MXCT: adoption requires a checked durable writable copy");
        Connection offline;
        offline.configure(config);
        {
            auto locker = offline.lifecycle_lock();
            offline.initialize(locker, &inventory);
        }
        offline.disconnect();
    }

    inline std::unique_lock<std::mutex> Connection::lifecycle_lock() {
        std::unique_lock<std::mutex> lock(m_mdbx_mutex);
#       if defined(MDBXC_TEST_INJECT_CATALOG_FAILURE)
        if (m_opening_catalog && detail::storage_v1::setup_checkpoint())
            detail::storage_v1::setup_checkpoint()();
#       endif
        m_open_completed.wait(lock, [this] { return !m_opening_catalog; });
        return lock;
    }

    inline void Connection::configure(const Config& config) {
        auto locker = lifecycle_lock();
        if (m_env) {
            throw std::logic_error(
                "Connection::configure() must be called before connect()");
        }
#       if __cplusplus >= 201703L
        m_config = config;
#       else
        m_config.reset(new Config(config));
#       endif
    }

    inline void Connection::connect() {
        auto locker = lifecycle_lock();
        if (m_env) return;
        if (!m_config) throw std::logic_error("No configuration provided.");
        m_shutdown_requested = false;
        initialize(locker);
    }

    inline void Connection::connect(const Config& config) {
        auto locker = lifecycle_lock();
        if (m_env) {
            // Successful initialization normalizes InitializeEmpty to Checked.
            detail::storage_v1::require(config.storage_mode == m_config->storage_mode,
                    "MXCT: requested storage mode differs from the open connection");
            return;
        }
#       if __cplusplus >= 201703L
        m_config = config;
#       else
        m_config.reset(new Config(config));
#       endif
        m_shutdown_requested = false;
        initialize(locker);
    }

    inline void Connection::disconnect() {
        int rc;
#       if MDBXC_SYNC_ENABLED
        LogicalDbiCaptureMap retired_captures;
#       endif
        {
            auto locker = lifecycle_lock();
            rc = cleanup();
#           if MDBXC_SYNC_ENABLED
            if (!m_env) retired_captures.swap(m_logical_dbi_captures);
#           endif
        }
        check_mdbx(rc, rc == MDBX_BUSY ? "Cannot disconnect while transaction handles are open."
                                       : "Failed to close environment");
    }

    inline void Connection::shutdown() {
        if (!request_shutdown()) {
            return;
        }
        wait_for_no_txn_handles();
        disconnect();
    }

    inline bool Connection::is_connected() const {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        return m_env != nullptr;
    }

    inline bool Connection::is_read_only() const {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        return m_config ? m_config->read_only : false;
    }

    inline MDBX_env* Connection::reserve_transaction(std::uint64_t generation,
                                                     bool replace_manual) {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        if (generation && generation != environment_generation()) {
            throw std::invalid_argument("Cannot restart a transaction after disconnect");
        }
        if (m_shutdown_requested) {
            throw std::logic_error("Connection shutdown is in progress.");
        }
        if (!m_env) {
            throw std::logic_error("Connection is not connected.");
        }
        if (current_thread_has_txn()) {
            throw std::logic_error(
                "A transaction is already active on this connection's thread. "
                "Reuse it through table operations or pass the active transaction explicitly."
            );
        }
        if (replace_manual) {
            const auto prior = m_transactions.find(std::this_thread::get_id());
            if (prior != m_transactions.end() && !prior->second->handle()) {
                // A direct commit or rollback can leave a completed guard in the map.
                // Retire that entry before reserving or allocating its replacement.
                m_transactions.erase(prior);
            }
        }
        register_txn_handle();
        return m_env;
    }

    inline void Connection::reserve_writer_restart(std::uint64_t generation) {
        reserve_transaction(generation);
    }

    inline Transaction Connection::transaction(TransactionMode mode) {
        MDBX_env* env = reserve_transaction();
        return Transaction(static_cast<TransactionTracker*>(this), env, mode, environment_generation());
    }

    inline bool Connection::owns_active_transaction(const Transaction& txn) const {
        // A live registered handle prevents coordinated shutdown from closing its environment.
        return txn.m_registry == this && txn.is_active_on_this_thread() && txn.m_env == m_env;
    }

    inline void Connection::begin(TransactionMode mode) {
        // Own the reserved handle before allocating the manual guard/control
        // block. A failed allocation then releases it through the local guard.
        MDBX_env* env = reserve_transaction(0, /*replace_manual=*/true);
        Transaction pending(static_cast<TransactionTracker*>(this), env, mode, environment_generation());
        std::shared_ptr<Transaction> txn(new Transaction(std::move(pending)));
        std::lock_guard<std::mutex> lock(m_mdbx_mutex);
        m_transactions[std::this_thread::get_id()] = std::move(txn);
    }

    inline void Connection::commit() {
        detail::reject_mapped_read_reentry();
        const std::thread::id tid = std::this_thread::get_id();
        std::shared_ptr<Transaction> txn;
        {
            std::lock_guard<std::mutex> lock(m_mdbx_mutex);
            std::unordered_map<std::thread::id,
                               std::shared_ptr<Transaction>>::iterator it =
                m_transactions.find(tid);
            if (it == m_transactions.end()) {
                throw std::logic_error("No transaction for this thread.");
            }
            txn = it->second;
        }
        try {
            txn->commit();
        } catch (...) {
            erase_manual_transaction_if_current(tid, txn);
            throw;
        }
        erase_manual_transaction_if_current(tid, txn);
    }

    inline void Connection::rollback() {
        detail::reject_mapped_read_reentry();
        const std::thread::id tid = std::this_thread::get_id();
        std::shared_ptr<Transaction> txn;
        {
            std::lock_guard<std::mutex> lock(m_mdbx_mutex);
            std::unordered_map<std::thread::id,
                               std::shared_ptr<Transaction>>::iterator it =
                m_transactions.find(tid);
            if (it == m_transactions.end()) {
                throw std::logic_error("No transaction for this thread.");
            }
            txn = it->second;
        }
        try {
            txn->rollback();
        } catch (...) {
            erase_manual_transaction_if_current(tid, txn);
            throw;
        }
        erase_manual_transaction_if_current(tid, txn);
    }

    inline void Connection::erase_manual_transaction_if_current(
            const std::thread::id& tid,
            const std::shared_ptr<Transaction>& txn) {
        std::lock_guard<std::mutex> lock(m_mdbx_mutex);
        std::unordered_map<std::thread::id,
                           std::shared_ptr<Transaction>>::iterator it =
            m_transactions.find(tid);
        if (it != m_transactions.end() && it->second == txn) {
            m_transactions.erase(it);
        }
    }

    inline void Connection::on_read_reset(const Transaction* guard) {
        std::lock_guard<std::mutex> lock(m_mdbx_mutex);
        auto it = m_transactions.find(std::this_thread::get_id());
        if (it != m_transactions.end() && it->second.get() == guard) {
            m_transactions.erase(it);
        }
    }

    inline std::shared_ptr<Transaction> Connection::current_txn() const {
        std::lock_guard<std::mutex> lock(m_mdbx_mutex);
        auto it = m_transactions.find(std::this_thread::get_id());
        return (it != m_transactions.end() && it->second && it->second->handle() &&
                thread_txn() == it->second->handle()) ? it->second : nullptr;
    }

    inline MDBX_env* Connection::env_handle() noexcept {
        return m_env;
    }

    inline int64_t Connection::max_dupsort_value_size() const {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        return m_config ? m_config->max_dupsort_value_size : Config().max_dupsort_value_size;
    }

    inline EnvironmentInfo Connection::inspect_environment(const Transaction& txn) const {
        if (!owns_active_transaction(txn)) {
            throw std::invalid_argument("Environment inspection requires an active local transaction");
        }
        EnvironmentInfo result{};
        MDBX_envinfo info{};
        check_mdbx(mdbx_env_info_ex(m_env, txn.handle(), &info, sizeof(info)), "Environment geometry");
        result.lower = info.mi_geo.lower;
        result.current = info.mi_geo.current;
        result.upper = info.mi_geo.upper;
        result.growth = info.mi_geo.grow;
        result.shrink = info.mi_geo.shrink;
        result.page_size = info.mi_dxb_pagesize;
        check_mdbx(mdbx_env_get_flags(m_env, &result.flags), "Environment flags");
        result.read_only = (result.flags & MDBX_RDONLY) != 0;
        result.write_map = (result.flags & MDBX_WRITEMAP) != 0;
        result.relaxed_sync = (result.flags & (MDBX_NOMETASYNC | MDBX_UTTERLY_NOSYNC)) != 0;
        result.transaction_relaxed_sync =
            (mdbx_txn_flags(txn.handle()) & (MDBX_TXN_NOMETASYNC | MDBX_TXN_NOSYNC)) != 0;
        const int key = mdbx_env_get_maxkeysize_ex(m_env, MDBX_DB_DEFAULTS);
        const int value = mdbx_env_get_maxvalsize_ex(m_env, MDBX_DB_DEFAULTS);
        const int duplicate = mdbx_env_get_maxvalsize_ex(m_env, MDBX_DUPSORT);
        if (key < 0 || value < 0 || duplicate < 0) throw MdbxException("Invalid environment limits");
        result.max_key_bytes = static_cast<std::size_t>(key);
        result.max_value_bytes = static_cast<std::size_t>(value);
        result.max_dupsort_value_bytes = static_cast<std::size_t>(duplicate);
        MDBX_dbi maximum = 0, catalog = 0;
        check_mdbx(mdbx_env_get_maxdbs(m_env, &maximum), "Environment DBI limit");
        result.max_dbs = maximum;
        check_mdbx(mdbx_dbi_open(txn.handle(), nullptr, MDBX_DB_DEFAULTS, &catalog), "Catalog open");
        MDBX_stat stat{};
        check_mdbx(mdbx_dbi_stat(txn.handle(), catalog, &stat, sizeof(stat)), "Catalog size");
        result.catalog_entries = stat.ms_entries;
        result.catalog_last_modification = stat.ms_mod_txnid;
        return result;
    }

    inline CheckedInventory Connection::inspect_checked_inventory(const Transaction& txn) const {
        if (!owns_active_transaction(txn)) {
            throw std::invalid_argument("Inventory inspection requires an active local transaction");
        }
        detail::storage_v1::require(checked_storage() && m_catalog.active(), "MXCT: no proven inventory");
        const auto count = m_catalog.inspect_size(txn.handle());
        return CheckedInventory{count.entries - count.internal, count.internal};
    }

    inline std::uint64_t Connection::named_table_count(const Transaction& txn) const {
        if (!owns_active_transaction(txn)) {
            throw std::invalid_argument("Table count requires an active local transaction");
        }
        std::uint64_t count = 0;
        const auto increment = [](void* context, const MDBX_txn*, const MDBX_val*, MDBX_db_flags_t,
                                  const MDBX_stat*, MDBX_dbi) noexcept -> int {
            ++*static_cast<std::uint64_t*>(context);
            return MDBX_SUCCESS;
        };
        check_mdbx(mdbx_enumerate_tables(txn.handle(), increment, &count), "Count named tables");
        return count;
    }

    inline TableInfo Connection::inspect_table(const std::string& name, const Transaction& txn,
                                               MDBX_db_flags_t expected) const {
        const unsigned allowed = MDBX_REVERSEKEY | MDBX_INTEGERKEY | MDBX_DUPSORT |
                                 MDBX_DUPFIXED | MDBX_INTEGERDUP | MDBX_REVERSEDUP;
        if (!owns_active_transaction(txn) || !detail::valid_native_name(name) ||
            is_reserved_dbi_name(name) || (static_cast<unsigned>(expected) & ~allowed) != 0) {
            throw std::invalid_argument("Invalid transaction, name or flags for table inspection");
        }
        // Shared with sync. Catalog hits may also be ordinary application rows.
        const auto info = dbi_detail::lookup_named_dbi(txn.handle(), name);
        TableInfo result;
        if (!info.found) return result;
        result.flags = static_cast<std::uint32_t>(info.flags);
        if (info.flags != expected) {
            result.status = TableStatus::Incompatible;
            return result;
        }
        result.status = TableStatus::FlagsMatch;
        result.entries = info.stat.ms_entries;
        result.branch_pages = info.stat.ms_branch_pages;
        result.leaf_pages = info.stat.ms_leaf_pages;
        result.overflow_pages = info.stat.ms_overflow_pages;
        result.depth = info.stat.ms_depth;
        result.last_modification = info.stat.ms_mod_txnid;
        return result;
    }

#if defined(MDBXC_TEST_BINDING_CHECKPOINTS)
    namespace detail {
        // Only the transaction-table tests coordinate publication and close failures.
        void before_binding_publication_for_test() noexcept;
        void before_binding_wait_for_test() noexcept;
        int after_environment_close_for_test() noexcept;
    }
#endif

    inline TableOpenStatus Connection::bind_table(const std::string& name, const Transaction& txn,
                                                  MDBX_db_flags_t flags, bool strict, MDBX_dbi& dbi,
                                                  bool* builtin) {
        bool* pending = txn.mode() == TransactionMode::WRITABLE ? &txn.pending_writer_bindings() : nullptr;
        return bind_table(name, txn.handle(), static_cast<std::uint64_t>(txn.activation_id()),
                          pending, flags, strict, dbi, builtin);
    }

    inline TableOpenStatus Connection::bind_table(const std::string& name, MDBX_txn* txn,
                                                  std::uint64_t activation, bool* pending,
                                                  MDBX_db_flags_t flags, bool strict, MDBX_dbi& dbi,
                                                  bool* builtin) {
        if (builtin) *builtin = false;
        if (!detail::valid_native_name(name)) {
            throw std::invalid_argument("Invalid tracked DBI name");
        }
        // Serialize first managed bind, never probe a live comparator with a
        // native open. Repeated binds only need a snapshot-local point probe.
        std::unique_lock<std::mutex> lock(m_binding_mutex);
        const bool create = (flags & MDBX_CREATE) != 0;
        // Standalone ACCEDE adopts the existing format; it is not a
        // persistent flag or evidence of the comparator used by a live DBI.
        const bool accede = !strict && flags == MDBX_DB_ACCEDE;
        auto expected = static_cast<MDBX_db_flags_t>(flags & ~MDBX_CREATE);
        const bool present = dbi_detail::catalog_contains(txn, name.data(), name.size());
        if (strict && create && present) return TableOpenStatus::AlreadyExists;
        if (strict && !create && !present) return TableOpenStatus::NotFound;
        auto known = m_bindings.find(name);
        // A newly committed table can be visible between native commit
        // and publication of its local provenance. Never wait on a miss:
        // an older snapshot cannot see an uncommitted creation.
        while (present && known != m_bindings.end() && known->second.creator &&
               known->second.creator != activation) {
#           if defined(MDBXC_TEST_BINDING_CHECKPOINTS)
            detail::before_binding_wait_for_test();
#           endif
            m_binding_cv.wait(lock);
            known = m_bindings.find(name);
        }
        if (present && known != m_bindings.end()) {
            if (accede) expected = known->second.flags;
            else if (expected != known->second.flags) {
                if (strict) return TableOpenStatus::FlagsMismatch;
                throw MdbxException("Tracked table flags mismatch", MDBX_INCOMPATIBLE);
            }
            // Opening by name imports the proven handle into older snapshots.
            check_mdbx(mdbx_dbi_open(txn, name.c_str(), expected, &dbi),
                       "Bind tracked table");
            if (known->second.dbi != dbi) {
                m_bindings.erase(known);
                if (strict) return TableOpenStatus::UnverifiedComparator;
            } else if (builtin) {
                *builtin = true;
            }
            return TableOpenStatus::Opened;
        }

        if (present) {
            const auto info = dbi_detail::lookup_named_dbi(txn, name);
            if (!info.found) {
                if (strict) return TableOpenStatus::NotFound;
                throw MdbxException("Application row occupies DBI name", MDBX_INCOMPATIBLE);
            }
            if (accede) expected = info.flags;
            else if (info.flags != expected) {
                if (strict) return TableOpenStatus::FlagsMismatch;
                throw MdbxException("Tracked table flags mismatch", MDBX_INCOMPATIBLE);
            }
            if (info.handle) {
                // Ordinary wrappers may use an existing custom comparator,
                // but cannot promote it to a built-in order.
                if (strict) return TableOpenStatus::UnverifiedComparator;
                check_mdbx(mdbx_dbi_open(txn, name.c_str(), expected, &dbi),
                           "Bind unverified table");
                return TableOpenStatus::Opened;
            }
        } else if (!create) {
            throw MdbxException("Missing tracked table", MDBX_NOTFOUND);
        } else if (!pending || !activation) {
            throw std::logic_error("Tracked table creation requires a managed writer");
        }

        // Allocate before native creation. No throwing work follows creation.
        Binding& binding = m_bindings[name];
        const int rc = mdbx_dbi_open(txn, name.c_str(), flags, &dbi);
        if (rc != MDBX_SUCCESS) {
            m_bindings.erase(name);
            check_mdbx(rc, "Open managed table");
        }
        if (present) {
            // Catalog enumeration can omit live slots not yet imported into
            // this transaction. A zero handle alone is not proof. Only a
            // fresh local bind establishes the built-in comparator.
            unsigned actual = 0, state = 0;
            const int flags_rc = mdbx_dbi_flags_ex(txn, dbi, &actual, &state);
            if (flags_rc != MDBX_SUCCESS || !(state & MDBX_DBI_FRESH) || actual != expected) {
                m_bindings.erase(name);
                check_mdbx(flags_rc, "Check managed table binding");
                return strict ? TableOpenStatus::UnverifiedComparator : TableOpenStatus::Opened;
            }
        }
        binding.dbi = dbi;
        binding.flags = expected;
        binding.creator = present ? 0 : activation;
        if (!present) *pending = true;
        if (builtin) *builtin = true;
        return TableOpenStatus::Opened;
    }

#if MDBXC_SYNC_ENABLED
    inline int Connection::open_sync_user_dbi(MDBX_txn* txn, const std::string& name,
                                               MDBX_db_flags_t flags, MDBX_dbi& dbi, bool* builtin) {
        if (builtin) *builtin = false;
        if (!detail::valid_native_name(name)) return MDBX_EINVAL;
        // A caller-owned native transaction has no managed completion hook.
        // Preserve native apply, but never certify its comparator.
        WriterBindings* writer = nullptr;
        if (!m_config->track_table_bindings || !managed_binding_owner(txn, writer)) {
            return mdbx_dbi_open(txn, name.c_str(), flags, &dbi);
        }
        try {
            bind_table(name, txn, writer ? writer->activation : 0, writer ? &writer->pending : nullptr,
                       flags, false, dbi, builtin);
        } catch (const MdbxException& error) {
            // Sync preflight translates these two native codes to conflicts.
            if (error.error_code() != MDBX_INCOMPATIBLE && error.error_code() != MDBX_EINVAL) throw;
            return error.error_code();
        }
        return MDBX_SUCCESS;
    }
#endif

    inline void Connection::on_bindings_finished(std::uint64_t creator, bool committed) noexcept {
#       if defined(MDBXC_TEST_BINDING_CHECKPOINTS)
        if (committed) detail::before_binding_publication_for_test();
#       endif
        std::lock_guard<std::mutex> lock(m_binding_mutex);
        for (auto it = m_bindings.begin(); it != m_bindings.end();) {
            if (it->second.creator == creator) {
                if (!committed) {
                    it = m_bindings.erase(it);
                    continue;
                }
                it->second.creator = 0;
            }
            ++it;
        }
        m_binding_cv.notify_all();
    }

#   if MDBXC_SYNC_ENABLED
    inline void Connection::require_unchecked_sync() {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        detail::storage_v1::require(!m_checked_connection &&
                (!m_config || m_config->storage_mode == StorageMode::Unchecked),
                "MXCT: sync engine is not qualified");
        m_storage_mode_set = true;
    }

    inline void Connection::attach_sync_capture(sync::ISyncCaptureSink* sink) {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        if (sink && (m_checked_connection || m_opening_catalog))
            throw MdbxException("MXCT: sync capture is not qualified", MDBX_INCOMPATIBLE);
        m_sync_capture = sink;
        m_sync_capture_token = ++m_next_sync_capture_token;
    }

    inline void Connection::detach_sync_capture() {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        m_sync_capture = nullptr;
        m_sync_capture_token = ++m_next_sync_capture_token;
    }

    inline sync::ISyncCaptureSink* Connection::sync_capture() const {
        return m_sync_capture;
    }

    inline void Connection::validate_sync_dbi_write(
            MDBX_txn* txn,
            const std::string& dbi_name,
            sync::ChangeOpType op_type) {
        try {
            (void)op_type;
            sync::NodeId designated_writer_origin{};
            if (selective_scope_writer_for_dbi(
                    txn, dbi_name, designated_writer_origin)) {
                sync::ISyncCaptureSink* sink = sync_capture();
                if (sink == nullptr ||
                    !sink->supports_selective_scope_capture()) {
                    throw std::logic_error(
                        "selective replication DBI requires an attached scope-aware sync capture sink");
                }
                if (sync_capture_suppressed(txn)) {
                    throw std::logic_error(
                        "public raw sync capture suppression cannot bypass a "
                        "selective replication DBI");
                }

                sync::MetaStore meta(m_env);
                sync::NodeId local_node_id{};
                if (!meta.open_existing(txn) ||
                    !meta.try_get_node_id(txn, local_node_id)) {
                    throw std::logic_error(
                        "selective replication DBI requires an initialized local node identity");
                }
                if (sync::compare_node_id(local_node_id,
                                          designated_writer_origin) != 0) {
                    throw std::logic_error(
                        "non-designated origin cannot locally mutate a selective replication DBI");
                }
            }
            if (!is_sync_versioned_dbi(txn, dbi_name) &&
                !is_sync_logical_dbi(txn, dbi_name)) {
                return;
            }
            if (is_sync_logical_dbi(txn, dbi_name)) {
                throw std::logic_error(
                    "registered logical DBI must be mutated through its "
                    "automatic logical capture-enabled table API");
            }
            throw std::logic_error(
                "registered source-version-wins DBI must be mutated through "
                "VersionedKeyValueTable");
        } catch (...) {
            mark_sync_capture_failed(txn);
            throw;
        }
    }

    inline Connection::SyncCaptureSuppressionScope::
    SyncCaptureSuppressionScope(Connection& connection, MDBX_txn* txn)
        : m_connection(&connection) {
        connection.begin_suppression(txn, this, SuppressionKind::Raw);
    }

    inline Connection::SyncCaptureSuppressionScope::
    ~SyncCaptureSuppressionScope() noexcept {
        m_connection->end_suppression(this);
    }

    inline Connection::LogicalDbiApplySuppressionScope::
    LogicalDbiApplySuppressionScope(Connection& connection, MDBX_txn* txn)
        : m_connection(&connection) {
        connection.begin_suppression(txn, this, SuppressionKind::LogicalApply);
    }

    inline Connection::LogicalDbiApplySuppressionScope::
    ~LogicalDbiApplySuppressionScope() noexcept {
        m_connection->end_suppression(this);
    }

    inline std::uint64_t Connection::sync_apply_generation() const {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        return m_sync_apply_generation;
    }

    inline std::uint64_t Connection::add_sync_apply_observer(
        sync::ISyncApplyObserver* observer) {
        return add_sync_apply_observer_impl(observer, nullptr);
    }

    inline std::uint64_t Connection::add_sync_apply_observer_for_dbis(
        sync::ISyncApplyObserver* observer,
        const std::vector<std::string>& dbi_names) {
        if (dbi_names.empty()) {
            throw std::invalid_argument(
                "Connection::add_sync_apply_observer_for_dbis DBI names cannot be empty");
        }
        return add_sync_apply_observer_impl(observer, &dbi_names);
    }

    inline std::uint64_t Connection::add_sync_apply_observer_impl(
        sync::ISyncApplyObserver* observer,
        const std::vector<std::string>* dbi_names) {
        if (observer == nullptr) {
            throw std::invalid_argument(
                "Connection::add_sync_apply_observer observer cannot be null");
        }
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        std::shared_ptr<SyncApplyObserverState> entry(
            new SyncApplyObserverState);
        entry->token = ++m_next_sync_apply_observer_token;
        entry->observer = observer;
        entry->in_flight = 0;
        entry->removed = false;
        entry->has_dbi_name_filter = dbi_names != nullptr;
        if (dbi_names != nullptr) {
            entry->dbi_names = *dbi_names;
        }
        m_sync_apply_observers.push_back(entry);
        return entry->token;
    }

    inline bool Connection::remove_sync_apply_observer(std::uint64_t token) {
        std::unique_lock<std::mutex> locker(m_mdbx_mutex);
        std::shared_ptr<SyncApplyObserverState> removed;
        for (std::vector<std::shared_ptr<SyncApplyObserverState>>::iterator it =
                 m_sync_apply_observers.begin();
             it != m_sync_apply_observers.end(); ++it) {
            if ((*it)->token == token) {
                removed = *it;
                removed->removed = true;
                m_sync_apply_observers.erase(it);
                break;
            }
        }
        if (!removed) {
            return false;
        }
        std::size_t own_in_flight = 0;
        for (std::size_t i = 0; i < removed->active_callback_threads.size();
             ++i) {
            if (removed->active_callback_threads[i] ==
                std::this_thread::get_id()) {
                ++own_in_flight;
            }
        }
        while (removed->in_flight > own_in_flight) {
            m_sync_apply_observer_cv.wait(locker);
            own_in_flight = 0;
            for (std::size_t i = 0;
                 i < removed->active_callback_threads.size(); ++i) {
                if (removed->active_callback_threads[i] ==
                    std::this_thread::get_id()) {
                    ++own_in_flight;
                }
            }
        }
        return true;
    }

    inline std::uint64_t Connection::sync_capture_token() const {
        return m_sync_capture_token;
    }

    inline Connection::SyncApplyReadGuard Connection::sync_apply_read_guard() const {
        return SyncApplyReadGuard(m_sync_apply_mutex);
    }

    inline Connection::SyncApplyWriteGuard Connection::sync_apply_write_guard() const {
        return SyncApplyWriteGuard(m_sync_apply_mutex);
    }

    inline bool Connection::restore_sync_capture_if_current(
        sync::ISyncCaptureSink* expected_sink,
        std::uint64_t expected_token,
        sync::ISyncCaptureSink* restore_sink,
        std::uint64_t restore_token) {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        if ((restore_sink && (m_checked_connection || m_opening_catalog)) ||
            m_sync_capture != expected_sink ||
            m_sync_capture_token != expected_token) {
            return false;
        }
        m_sync_capture = restore_sink;
        m_sync_capture_token = restore_token;
        return true;
    }

    inline void Connection::mark_sync_capture_failed(MDBX_txn* txn) noexcept {
        if (txn == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> locker(m_sync_capture_failure_mutex);
        m_sync_capture_failed_txn = txn;
    }

    inline bool Connection::sync_capture_failed(MDBX_txn* txn) const noexcept {
        if (txn == nullptr) {
            return false;
        }
        std::lock_guard<std::mutex> locker(m_sync_capture_failure_mutex);
        return m_sync_capture_failed_txn == txn;
    }

    inline void Connection::clear_sync_capture_failed(MDBX_txn* txn) noexcept {
        if (txn == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> locker(m_sync_capture_failure_mutex);
        if (m_sync_capture_failed_txn == txn) {
            m_sync_capture_failed_txn = nullptr;
        }
    }

    // The guard types cannot move. Their addresses identify nested scopes
    // without depending on the lifetime or reuse of a native writer handle.
    inline void Connection::begin_suppression(
            MDBX_txn* txn, const void* owner, SuppressionKind kind) {
        if (checked_storage())
            throw MdbxException("MXCT: sync suppression is not qualified", MDBX_INCOMPATIBLE);
        if (txn == nullptr) throw std::invalid_argument("Null sync suppression transaction");
        checked_txn_env(txn, m_env, "Connection sync suppression");
        const auto flags = mdbx_txn_flags(txn);
        if (flags == MDBX_TXN_INVALID || (flags & (MDBX_TXN_RDONLY | MDBX_TXN_BLOCKED))) {
            throw std::invalid_argument("Sync suppression requires an active writer");
        }
        const Suppression entry{txn, owner, kind, thread_txn() == txn};
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        m_suppressions.push_back(entry);
    }

    inline void Connection::end_suppression(const void* owner) noexcept {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        for (auto it = m_suppressions.begin(); it != m_suppressions.end(); ++it) {
            if (it->owner == owner) {
                m_suppressions.erase(it);
                return;
            }
        }
    }

    inline void Connection::retire_suppressions(MDBX_txn* txn) noexcept {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        m_suppressions.erase(std::remove_if(m_suppressions.begin(), m_suppressions.end(),
            [txn](const Suppression& entry) { return entry.txn == txn; }), m_suppressions.end());
    }

    inline bool Connection::suppressed(MDBX_txn* txn, SuppressionKind kind) const {
        if (txn == nullptr) return false;
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        for (const auto& entry : m_suppressions) {
            if (entry.txn == txn && entry.kind == kind && entry.managed == (thread_txn() == txn)) return true;
        }
        return false;
    }

    inline bool Connection::sync_capture_suppressed(MDBX_txn* txn) const {
        return suppressed(txn, SuppressionKind::Raw);
    }

    inline bool Connection::logical_dbi_apply_suppressed(MDBX_txn* txn) const {
        return suppressed(txn, SuppressionKind::LogicalApply);
    }

    inline void Connection::ensure_sync_capture_txn_supported(
            MDBX_txn* txn,
            const char* context) const {
        bool capture_attached = false;
        {
            std::lock_guard<std::mutex> locker(m_mdbx_mutex);
            capture_attached = m_sync_capture != nullptr;
        }
        if (!capture_attached) {
            return;
        }
        if (thread_txn() == txn) {
            return;
        }
        const MDBX_txn_flags_t flags = mdbx_txn_flags(txn);
        if ((static_cast<int>(flags) &
             static_cast<int>(MDBX_TXN_RDONLY)) != 0) {
            return;
        }
        throw std::logic_error(
            std::string(context) +
            " cannot use caller-created raw writable MDBX_txn* while sync capture is attached; "
            "use mdbx_containers::Transaction or Connection::begin()/commit()");
    }

    inline void Connection::ensure_sync_dbi_external_txn_supported(
            MDBX_txn* txn,
            const std::string& dbi_name,
            const char* context) const {
        if (thread_txn() == txn) {
            return;
        }
        const MDBX_txn_flags_t flags = mdbx_txn_flags(txn);
        if ((static_cast<int>(flags) &
             static_cast<int>(MDBX_TXN_RDONLY)) != 0) {
            return;
        }
        sync::NodeId selective_writer{};
        if (selective_scope_writer_for_dbi(txn, dbi_name, selective_writer)) {
            throw std::logic_error(
                std::string(context) +
                " cannot use caller-created raw writable MDBX_txn* with a "
                "selective replication DBI; use Connection::transaction()");
        }
        if (!is_sync_versioned_dbi(txn, dbi_name) &&
            !is_sync_logical_dbi(txn, dbi_name)) {
            return;
        }
        if (is_sync_logical_dbi(txn, dbi_name)) {
            throw std::logic_error(
                std::string(context) +
                " cannot use caller-created raw writable MDBX_txn* with a "
                "registered logical DBI; use Connection::transaction() and "
                "the bound automatic logical table API");
        }
        throw std::logic_error(
            std::string(context) +
            " cannot use caller-created raw writable MDBX_txn* with a "
            "registered source-version-wins DBI; use VersionedKeyValueTable");
    }

    inline void Connection::ensure_logical_dbi_capture_session_supported(
            MDBX_txn* txn, const std::string& dbi_name) const {
        checked_txn_env(txn, m_env,
                        "Connection logical capture session");
        if (is_sync_logical_dbi(txn, dbi_name)) {
            throw std::logic_error(
                "registered automatic logical DBI cannot use a legacy typed "
                "capture session");
        }
    }

    inline bool Connection::is_sync_versioned_dbi(
            MDBX_txn* txn,
            const std::string& dbi_name) const {
        checked_txn_env(txn, m_env, "Connection::is_sync_versioned_dbi");
        static const char versioned_dbi_registry_name[] =
            "_mdbxc_versioned_dbis";
        if (!dbi_detail::catalog_contains(txn, versioned_dbi_registry_name)) return false;
        MDBX_dbi registry_dbi = 0;
        const int open_rc = mdbx_dbi_open(
            txn, versioned_dbi_registry_name,
            static_cast<MDBX_db_flags_t>(0),
            &registry_dbi);
        if (open_rc == MDBX_NOTFOUND) {
            return false;
        }
        check_mdbx(open_rc,
                   "Connection failed to open versioned DBI registry");
        MDBX_val key = {
            dbi_name.empty() ? nullptr : const_cast<char*>(dbi_name.data()),
            dbi_name.size()
        };
        MDBX_val value;
        const int get_rc = mdbx_get(txn, registry_dbi, &key, &value);
        if (get_rc == MDBX_NOTFOUND) {
            return false;
        }
        check_mdbx(get_rc,
                   "Connection failed to query versioned DBI registry");
        return true;
    }

    inline bool Connection::is_sync_logical_dbi(
            MDBX_txn* txn,
            const std::string& dbi_name) const {
        checked_txn_env(txn, m_env, "Connection::is_sync_logical_dbi");
        static const char binding_registry_name[] =
            "_mdbxc_logical_dbi_bindings";
        if (!dbi_detail::catalog_contains(txn, binding_registry_name)) return false;
        MDBX_dbi bindings_dbi = 0;
        const int open_rc = mdbx_dbi_open(
            txn, binding_registry_name, static_cast<MDBX_db_flags_t>(0),
            &bindings_dbi);
        if (open_rc == MDBX_NOTFOUND) return false;
        check_mdbx(open_rc,
                   "Connection failed to open logical DBI binding registry");
        MDBX_val key = {
            dbi_name.empty() ? nullptr : const_cast<char*>(dbi_name.data()),
            dbi_name.size()
        };
        MDBX_val value;
        const int get_rc = mdbx_get(txn, bindings_dbi, &key, &value);
        if (get_rc == MDBX_NOTFOUND) return false;
        check_mdbx(get_rc,
                   "Connection failed to query logical DBI binding registry");
        if (value.iov_len < 26u) {
            throw std::runtime_error(
                "Connection found invalid logical DBI binding");
        }
        return true;
    }

    inline bool Connection::selective_scope_writer_for_dbi(
            MDBX_txn* txn,
            const std::string& dbi_name,
            sync::NodeId& designated_writer_origin) const {
        checked_txn_env(txn, m_env,
                        "Connection::selective_scope_writer_for_dbi");
        sync::SelectiveReplicationDbiBinding binding;
        if (!sync::SelectiveReplicationStore::find_existing_for_dbi(
                m_env, txn, dbi_name, binding)) {
            return false;
        }
        designated_writer_origin = binding.designated_writer_origin;
        return true;
    }

    inline void Connection::attach_logical_dbi_capture(
            const std::shared_ptr<sync::ILogicalDbiCapture>& capture) {
        if (!capture) {
            throw std::invalid_argument("Connection logical DBI capture is null");
        }
        const std::string capture_name = capture->dbi_name();
        const sync::LogicalSchemaRef capture_schema = capture->schema_ref();
        const sync::DbId capture_destination = capture->destination();
        if (capture_name.empty()) {
            throw std::invalid_argument("Connection logical DBI capture name is empty");
        }
        std::shared_ptr<sync::ILogicalDbiCapture> existing;
        {
            std::lock_guard<std::mutex> locker(m_mdbx_mutex);
            if (m_checked_connection || m_opening_catalog)
                throw MdbxException("MXCT: logical capture is not qualified", MDBX_INCOMPATIBLE);
            LogicalDbiCaptureMap::iterator it =
                m_logical_dbi_captures.find(capture_name);
            if (it == m_logical_dbi_captures.end()) {
                m_logical_dbi_captures[capture_name] = capture;
                return;
            }
            existing = it->second;
        }
        const sync::LogicalSchemaRef existing_schema = existing->schema_ref();
        if (existing->destination() != capture_destination ||
            existing_schema.schema_id != capture_schema.schema_id ||
            existing_schema.kind != capture_schema.kind ||
            existing_schema.schema_version != capture_schema.schema_version) {
            throw std::logic_error(
                "Connection logical DBI capture schema does not match existing binding");
        }
    }

    inline std::shared_ptr<sync::ILogicalDbiCapture>
    Connection::logical_dbi_capture_for(MDBX_txn* txn,
                                        const std::string& dbi_name) const {
        // This lookup runs inside the post-mutation failure fence, including
        // binding decode and the distinction between apply and public suppression.
        if (logical_dbi_apply_suppressed(txn)) {
            return std::shared_ptr<sync::ILogicalDbiCapture>();
        }
        sync::LogicalDbiBinding binding;
        sync::LogicalDbiBindingStore bindings(m_env);
        if (!bindings.get(txn, dbi_name, binding)) {
            return std::shared_ptr<sync::ILogicalDbiCapture>();
        }
        if (sync_capture_suppressed(txn)) {
            throw std::logic_error(
                "public raw sync capture suppression cannot bypass a registered "
                "automatic logical DBI binding");
        }
        std::shared_ptr<sync::ILogicalDbiCapture> capture;
        {
            std::lock_guard<std::mutex> locker(m_mdbx_mutex);
            std::map<std::string, std::shared_ptr<sync::ILogicalDbiCapture>>::
                const_iterator it = m_logical_dbi_captures.find(dbi_name);
            if (it != m_logical_dbi_captures.end()) capture = it->second;
        }
        if (!capture) {
            throw std::logic_error(
                "registered logical DBI has no active logical capture binding");
        }
        const sync::LogicalSchemaRef capture_schema = capture->schema_ref();
        if (capture->destination() != binding.destination ||
            capture_schema.schema_id != binding.schema.schema_id ||
            capture_schema.kind != binding.schema.kind ||
            capture_schema.schema_version != binding.schema.schema_version) {
            throw std::logic_error(
                "runtime logical DBI capture does not match durable binding");
        }
        return capture;
    }

    inline void Connection::record_logical_dbi_insert(
            MDBX_txn* txn, const std::string& dbi_name,
            const void* key, const void* value) {
        try {
            const std::shared_ptr<sync::ILogicalDbiCapture> capture =
                logical_dbi_capture_for(txn, dbi_name);
            if (capture) capture->record_insert(txn, key, value);
        } catch (...) {
            mark_sync_capture_failed(txn);
            throw;
        }
    }

    inline void Connection::record_logical_dbi_erase_key(
            MDBX_txn* txn, const std::string& dbi_name, const void* key) {
        try {
            const std::shared_ptr<sync::ILogicalDbiCapture> capture =
                logical_dbi_capture_for(txn, dbi_name);
            if (capture) capture->record_erase_key(txn, key);
        } catch (...) {
            mark_sync_capture_failed(txn);
            throw;
        }
    }

    inline void Connection::record_logical_dbi_erase_all_values(
            MDBX_txn* txn, const std::string& dbi_name,
            const void* key, const void* value) {
        try {
            const std::shared_ptr<sync::ILogicalDbiCapture> capture =
                logical_dbi_capture_for(txn, dbi_name);
            if (capture) capture->record_erase_all_values(txn, key, value);
        } catch (...) {
            mark_sync_capture_failed(txn);
            throw;
        }
    }

    inline void Connection::record_logical_dbi_erase_one_value(
            MDBX_txn* txn, const std::string& dbi_name,
            const void* key, const void* value) {
        try {
            const std::shared_ptr<sync::ILogicalDbiCapture> capture =
                logical_dbi_capture_for(txn, dbi_name);
            if (capture) capture->record_erase_one_value(txn, key, value);
        } catch (...) {
            mark_sync_capture_failed(txn);
            throw;
        }
    }

    inline void Connection::record_logical_dbi_clear(
            MDBX_txn* txn, const std::string& dbi_name) {
        try {
            const std::shared_ptr<sync::ILogicalDbiCapture> capture =
                logical_dbi_capture_for(txn, dbi_name);
            if (capture) capture->record_clear(txn);
        } catch (...) {
            mark_sync_capture_failed(txn);
            throw;
        }
    }

    inline void Connection::ensure_logical_dbi_operation_supported(
            MDBX_txn* txn, const std::string& dbi_name,
            const char* operation) const {
        if (!is_sync_logical_dbi(txn, dbi_name)) return;
        throw std::logic_error(std::string("registered logical DBI does not support ") +
                               operation +
                               "; use a supported automatic logical table mutation");
    }

    inline Connection::SyncApplyNotification Connection::mark_sync_apply_committed(
        std::size_t applied_batches,
        std::size_t applied_ops,
        const std::vector<std::string>& affected_dbi_names) {
        SyncApplyNotification notification;
        try {
            notification.affected_dbi_names = affected_dbi_names;
        } catch (...) {
            notification.affected_dbi_names.clear();
        }
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        try {
            notification.callbacks.reserve(m_sync_apply_observers.size());
        } catch (...) {
            ++m_sync_apply_generation;
            notification.generation = m_sync_apply_generation;
            notification.applied_batches = applied_batches;
            notification.applied_ops = applied_ops;
            return notification;
        }
        ++m_sync_apply_generation;
        notification.generation = m_sync_apply_generation;
        notification.applied_batches = applied_batches;
        notification.applied_ops = applied_ops;
        for (std::size_t i = 0; i < m_sync_apply_observers.size(); ++i) {
            const std::shared_ptr<SyncApplyObserverState>& state =
                m_sync_apply_observers[i];
            if (!state->removed && state->observer != nullptr &&
                sync_apply_observer_matches_dbi_names(
                    *state, notification.affected_dbi_names)) {
                SyncApplyObserverCallback callback;
                callback.state = state;
                callback.observer = state->observer;
                try {
                    notification.callbacks.push_back(callback);
                    ++state->in_flight;
                } catch (...) {
                    break;
                }
            }
        }
        return notification;
    }

    inline bool Connection::sync_apply_observer_matches_dbi_names(
        const SyncApplyObserverState& state,
        const std::vector<std::string>& affected_dbi_names) {
        if (!state.has_dbi_name_filter) {
            return true;
        }
        for (std::size_t i = 0; i < state.dbi_names.size(); ++i) {
            for (std::size_t j = 0; j < affected_dbi_names.size(); ++j) {
                if (state.dbi_names[i] == affected_dbi_names[j]) {
                    return true;
                }
            }
        }
        return false;
    }

    inline void Connection::notify_sync_apply_observers(
        const SyncApplyNotification& notification) noexcept {
        try {
            if (notification.callbacks.empty()) {
                return;
            }
            sync::SyncApplyEvent event;
            event.generation = notification.generation;
            event.applied_batches = notification.applied_batches;
            event.applied_ops = notification.applied_ops;
            try {
                event.affected_dbi_names = notification.affected_dbi_names;
            } catch (...) {
                event.affected_dbi_names.clear();
            }
            for (std::size_t i = 0; i < notification.callbacks.size(); ++i) {
                try {
                    begin_sync_apply_observer_callback(
                        notification.callbacks[i].state);
                    if (notification.callbacks[i].observer != nullptr) {
                        notification.callbacks[i].observer
                            ->on_sync_apply_committed(event);
                    }
                } catch (...) {
                    // Sync apply has already committed; observers are best-effort.
                }
                try {
                    finish_sync_apply_observer_callback(
                        notification.callbacks[i].state);
                } catch (...) {
                }
            }
        } catch (...) {
            // Sync apply has already committed; notification is best-effort.
        }
    }

    inline void Connection::begin_sync_apply_observer_callback(
        const std::shared_ptr<SyncApplyObserverState>& state) {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        state->active_callback_threads.push_back(std::this_thread::get_id());
    }

    inline void Connection::finish_sync_apply_observer_callback(
        const std::shared_ptr<SyncApplyObserverState>& state) {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        for (std::vector<std::thread::id>::iterator it =
                 state->active_callback_threads.begin();
             it != state->active_callback_threads.end(); ++it) {
            if (*it == std::this_thread::get_id()) {
                state->active_callback_threads.erase(it);
                break;
            }
        }
        if (state->in_flight != 0u) {
            --state->in_flight;
        }
        if (state->in_flight == 0u) {
            m_sync_apply_observer_cv.notify_all();
        }
    }

    template<class Visit>
    inline void Connection::visit_logical_captures(Visit visit) {
        // Discard must work under allocation pressure. Registration only adds
        // map nodes; disconnect cannot retire them until this handle is gone.
        // Keep iterator operations locked, but never invoke a callback locked.
        std::unique_lock<std::mutex> locker(m_mdbx_mutex);
        auto it = m_logical_dbi_captures.cbegin();
        while (it != m_logical_dbi_captures.cend()) {
            const auto capture = it->second;
            ++it;
            locker.unlock();
            visit(*capture);
            locker.lock();
        }
    }

    inline void Connection::on_pre_commit(MDBX_txn* txn) {
        if (sync_capture_failed(txn)) {
            throw std::logic_error(
                "Cannot commit transaction after sync capture failure");
        }
        try {
            sync::ISyncCaptureSink* sink = sync_capture();
            if (sink != nullptr) {
                sink->flush_in_txn(txn);
            }
            visit_logical_captures([txn](sync::ILogicalDbiCapture& capture) {
                capture.flush_in_txn(txn);
            });
            // Drop registrations before MDBX may recycle this handle.
            retire_suppressions(txn);
        } catch (...) {
            mark_sync_capture_failed(txn);
            throw;
        }
    }

    inline void Connection::on_discard(MDBX_txn* txn) noexcept {
        try {
            // txn is an identity token here. MDBX may already have consumed it.
            clear_sync_capture_failed(txn);
            retire_suppressions(txn);
            sync::ISyncCaptureSink* sink = sync_capture();
            if (sink != nullptr) {
                sink->discard_txn(txn);
            }
            visit_logical_captures([txn](sync::ILogicalDbiCapture& capture) {
                capture.discard_txn(txn);
            });
        } catch (...) {
            // discard must not throw; sink contract is noexcept.
        }
    }
#   endif

    inline void Connection::backup_to(const std::string& path, const BackupOptions& options) {
        if (!detail::valid_native_name(path))
            throw std::invalid_argument("Invalid backup path");
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        if (!m_env) {
            throw MdbxException("Connection is not connected.", MDBX_EINVAL);
        }
        if (m_shutdown_requested) {
            throw std::logic_error("Cannot backup during connection shutdown.");
        }

        MDBX_copy_flags_t flags = MDBX_CP_DEFAULTS;
        if (options.mode == BackupMode::Compact) {
            flags = static_cast<MDBX_copy_flags_t>(flags | MDBX_CP_COMPACT);
        }
        if (options.throttle_mvcc) {
            flags = static_cast<MDBX_copy_flags_t>(flags | MDBX_CP_THROTTLE_MVCC);
        }
        if (options.dont_flush) {
            flags = static_cast<MDBX_copy_flags_t>(flags | MDBX_CP_DONT_FLUSH);
        }
        if (options.force_dynamic_size) {
            flags = static_cast<MDBX_copy_flags_t>(flags | MDBX_CP_FORCE_DYNAMIC_SIZE);
        }

        const int rc = mdbx_env_copy(m_env, path.c_str(), flags);
        if (rc != MDBX_SUCCESS) {
            check_mdbx(rc, "mdbx_env_copy failed");
        }
    }

    inline void Connection::sync_to_disk(bool force, bool nonblock) {
        std::lock_guard<std::mutex> locker(m_mdbx_mutex);
        if (!m_env) {
            throw MdbxException("Connection is not connected.", MDBX_EINVAL);
        }
        const int rc = mdbx_env_sync_ex(m_env, force, nonblock);
        // mdbx_env_sync_ex returns MDBX_SUCCESS on flushed data and
        // MDBX_RESULT_TRUE when nothing was pending; both are success.
        if (rc != MDBX_SUCCESS && rc != MDBX_RESULT_TRUE) {
            check_mdbx(rc, "mdbx_env_sync_ex failed");
        }
    }

    inline detail::storage_v1::Catalog Connection::open_catalog(
            MDBX_env* env, StorageMode mode, const V101Inventory* adoption) {
        const bool checked = mode != StorageMode::Unchecked;
        const bool fresh = mode == StorageMode::InitializeEmpty;
        // Only this stack owns env. No operation on Connection can close it.
        // This local tracker is destroyed only after its guard has ended.
        // It must not dispatch the connection's capture or reset callbacks.
        struct Setup : TransactionTracker {} setup;
        Transaction txn(&setup, env, fresh || adoption ? TransactionMode::WRITABLE : TransactionMode::READ_ONLY);
#       if defined(MDBXC_TEST_INJECT_CATALOG_FAILURE)
        if (fresh && detail::storage_v1::setup_checkpoint())
            detail::storage_v1::setup_checkpoint()();
#       endif
        detail::storage_v1::Catalog catalog;
        if (!checked) {
            detail::storage_v1::require(!detail::storage_v1::Catalog::present(txn.handle()), "MXCT: checked connection required");
        } else {
            if (fresh) {
                MDBX_dbi main;
                MDBX_stat stat;
                check_mdbx(mdbx_dbi_open(txn.handle(), nullptr, MDBX_DB_DEFAULTS, &main), "Inspect fresh store");
                check_mdbx(mdbx_dbi_stat(txn.handle(), main, &stat, sizeof(stat)), "Check empty store");
                detail::storage_v1::require(!stat.ms_entries, "MXCT: initialization requires an empty inventory");
            }
            const bool register_copy = adoption && !detail::storage_v1::Catalog::present(txn.handle());
            catalog = detail::storage_v1::Catalog::bind(txn.handle(), fresh || register_copy);
            if (adoption) catalog.adopt(txn.handle(), *adoption, register_copy);
            catalog.audit(txn.handle());
        }
        txn.commit();
        return catalog;
    }

    inline detail::storage_v1::Association Connection::bind_checked_map(
            const std::string& name, const Transaction& txn, MDBX_db_flags_t flags,
            const detail::storage_v1::MapFormat& format, bool create_only, MDBX_dbi& dbi) {
        const auto expected = detail::storage_v1::physical_flags(format);
        detail::storage_v1::require((flags & ~MDBX_CREATE) == expected, "MXCT: unsupported flags");
        auto association = m_catalog.lookup(txn.handle(), name);
        const bool present = dbi_detail::catalog_contains(txn.handle(), name.data(), name.size());
        detail::storage_v1::require(present == (association.id != 0), "MXCT: unmarked or orphaned DBI");
        if (present) {
            detail::storage_v1::require(format == association.format, "MXCT: physical format mismatch");
            if (create_only) throw MdbxException("Table already exists", MDBX_KEYEXIST);
        } else if (!(flags & MDBX_CREATE)) {
            throw MdbxException("Table does not exist", MDBX_NOTFOUND);
        }
        const auto status = bind_table(name, txn, present ? expected : flags, true, dbi);
        detail::storage_v1::require(status == TableOpenStatus::Opened, "MXCT: unverified user DBI");
        if (!present) association = m_catalog.associate(txn.handle(), name, format);
        m_catalog.verify(txn.handle(), name, association, dbi);
        if (present && expected == MDBX_INTEGERKEY) {
            // Validate a contradictory physical width before the first
            // integer comparison, including through ordinary constructors.
            detail::MdbxCursorGuard cursor;
            check_mdbx(mdbx_cursor_open(txn.handle(), dbi, cursor.out()), "Inspect MXCT integer keys");
            MDBX_val first{}, value{};
            const int rc = mdbx_cursor_get(cursor.get(), &first, &value, MDBX_FIRST);
            if (rc != MDBX_NOTFOUND) {
                check_mdbx(rc, "Read first MXCT integer key");
                detail::storage_v1::require(first.iov_len == format.physical[
                        detail::storage_v1::Key + detail::storage_v1::Width],
                        "MXCT: incompatible integer key width");
                if (format.physical[detail::storage_v1::Kind] == detail::storage_v1::SingletonKind) {
                    MDBX_stat stat;
                    check_mdbx(mdbx_dbi_stat(txn.handle(), dbi, &stat, sizeof(stat)), "Inspect MXCT singleton");
                    const std::uint64_t zero = 0;
                    detail::storage_v1::require(stat.ms_entries == 1 && first.iov_len <= sizeof(zero) &&
                            std::memcmp(first.iov_base, &zero, first.iov_len) == 0,
                            "MXCT: singleton must contain only the zero key");
                }
            }
        }
        return association;
    }

    inline void Connection::initialize(std::unique_lock<std::mutex>& lock, const V101Inventory* adoption,
                                       OpenPolicy policy) {
        if (!environment_generation()) {
            throw std::overflow_error("Connection environment generations exhausted");
        }
        check_mdbx(m_config->validation_result(), "Invalid MDBX configuration");
        const auto mode = m_config->storage_mode;
        const bool checked = mode != StorageMode::Unchecked;
        detail::storage_v1::require(!m_storage_mode_set || checked == m_checked_connection,
                "MXCT: use a new connection to change storage policy");
#       if MDBXC_SYNC_ENABLED
        detail::storage_v1::require(!checked || (!m_sync_capture && m_logical_dbi_captures.empty()),
                "MXCT: detach capture before initialization");
#       endif
        MDBX_env* pending = nullptr;
        detail::storage_v1::Catalog catalog;
        // Opening may acquire the writer lock. Conversely, an ordinary
        // commit can acquire m_mdbx_mutex while holding the writer lock.
        // Serialize config/close with the open state, not that lock pair.
        if (checked) {
            m_opening_catalog = true;
            lock.unlock();
        }
        try {
            db_init(pending, policy);
            catalog = open_catalog(pending, mode, adoption);
        } catch (...) {
            if (pending) {
                const int rc = mdbx_env_close(pending);
                assert(rc != MDBX_BUSY && "private environment retained a transaction");
                (void)rc;
            }
            if (checked) {
                lock.lock();
                m_opening_catalog = false;
                m_open_completed.notify_all();
            }
            throw;
        }
        if (checked) {
            lock.lock();
            m_opening_catalog = false;
            m_open_completed.notify_all();
            m_config->storage_mode = StorageMode::Checked;
        }
        m_catalog = catalog;
        m_storage_mode_set = true;
        m_checked_connection = checked;
        m_env = pending;
        m_checked_open.store(checked, std::memory_order_release);
    }

    inline int Connection::cleanup() {
        if (has_txn_handles()) return MDBX_BUSY;
        m_transactions.clear();
        if (!m_env) return MDBX_SUCCESS;
        int rc = mdbx_env_close(m_env);
#       if defined(MDBXC_TEST_BINDING_CHECKPOINTS)
        if (rc == MDBX_SUCCESS) rc = detail::after_environment_close_for_test();
#       endif
        // libmdbx releases the environment even on a final flush error.
        if (rc == MDBX_BUSY) return rc;
        m_env = nullptr;
        m_environment_generation.fetch_add(1, std::memory_order_relaxed);
        m_catalog = detail::storage_v1::Catalog{};
        m_checked_open.store(false, std::memory_order_release);
        m_bindings.clear();
        m_shutdown_requested = false;
#       if MDBXC_SYNC_ENABLED
        m_suppressions.clear();
#       endif
        return rc;
    }

    inline bool Connection::request_shutdown() {
        auto locker = lifecycle_lock();
        if (!m_env) {
            m_shutdown_requested = false;
            return false;
        }
        if (current_thread_has_txn_handle()) {
            throw std::logic_error("Cannot shutdown from a thread with an open transaction handle.");
        }
        m_shutdown_requested = true;
        return true;
    }
    
    inline void Connection::db_init(MDBX_env*& env, OpenPolicy policy) {
#       if __cplusplus >= 201703L
        namespace fs = std::filesystem;
#       endif

        unsigned readers = static_cast<unsigned>(m_config->max_readers);
        if (!readers) {
            const auto cpus = (std::max)(1u, std::thread::hardware_concurrency());
            readers = cpus > Config::reader_limit() / 2 ? Config::reader_limit() : cpus * 2;
        }
        const auto prepare = [this, &env, readers]() {
            check_mdbx(mdbx_env_create(&env), "Failed to create environment");
            check_mdbx(mdbx_env_set_maxdbs(env, static_cast<MDBX_dbi>(m_config->max_dbs)),
                       "Failed to set max databases");
            check_mdbx(mdbx_env_set_maxreaders(env, readers), "Failed to set max readers");
        };

        MDBX_env_flags_t env_flags = MDBX_ACCEDE;
        if (m_config->storage_mode != StorageMode::Unchecked || policy != OpenPolicy::Default)
            env_flags |= MDBX_EXCLUSIVE;
        if (m_config->no_subdir)     env_flags |= MDBX_NOSUBDIR;
        if (m_config->read_only)     env_flags |= MDBX_RDONLY;
        if (!m_config->readahead)    env_flags |= MDBX_NORDAHEAD;
        if (m_config->writemap_mode) env_flags |= MDBX_WRITEMAP;

        std::string pathname = m_config->pathname;
        if (m_config->relative_to_exe && 
            !is_absolute_path(pathname) &&
            !is_explicitly_relative(pathname)) {
#       if __cplusplus >= 201703L
#           if __cplusplus >= 202002L
            const auto joined = detail::path_from_utf8(get_exec_dir()) / detail::path_from_utf8(pathname);
            pathname = u8string_to_string(joined.u8string());
#           else
            pathname = (fs::u8path(get_exec_dir()) / fs::u8path(pathname)).u8string();
#           endif
#       else
#           ifdef _WIN32
            pathname = get_exec_dir() + "\\" + pathname;
#           else
            pathname = get_exec_dir() + "/" + pathname;
#           endif
#       endif
        }
        const bool existing_only = m_config->storage_mode == StorageMode::Checked ||
                                   policy == OpenPolicy::ExistingExclusive;
        if (!existing_only && !m_config->read_only) {
            create_directories(pathname);
        }

#ifdef _WIN32
#   if __cplusplus >= 201703L
        const auto file_path = detail::path_from_utf8(pathname).lexically_normal();
#   else
        const auto file_path = utf8_to_wide(lexically_normal_compat(pathname));
#   endif
        const auto open = [&env, &file_path](MDBX_env_flags_t flags, mdbx_mode_t mode) {
            return mdbx_env_openW(env, file_path.c_str(), flags, mode);
        };
#else
        const auto open = [&env, &pathname](MDBX_env_flags_t flags, mdbx_mode_t mode) {
            return mdbx_env_open(env, pathname.c_str(), flags, mode);
        };
#endif

        const auto require_durable = [](unsigned flags) {
            if (flags & (MDBX_NOMETASYNC | MDBX_UTTERLY_NOSYNC))
                throw MdbxException("Durable writes requested but MDBX uses relaxed sync", MDBX_INCOMPATIBLE);
        };
        // A writable native open can initialize a short file even with mode
        // zero, or commit a geometry change before any transaction starts.
        // Probe the same resolved path first. Exclusive is used only for the
        // fresh file reserved by MXVO itself; it must still be initialized.
        bool existing = existing_only;
        if (!m_config->read_only && policy != OpenPolicy::Exclusive) {
            prepare();
            const auto flags = static_cast<MDBX_env_flags_t>((env_flags & ~MDBX_WRITEMAP) | MDBX_RDONLY);
            const int rc = open(flags, 0);
            existing = rc == MDBX_SUCCESS;
            if (existing_only || rc != MDBX_ENOFILE) {
                check_mdbx(rc, "Failed to inspect existing environment");
                if (m_config->storage_mode == StorageMode::Unchecked) {
                    if (m_config->sync_durable) {
                        // The lock file can already advertise a relaxed owner.
                        // Reject it before requesting writable geometry.
                        MDBX_envinfo info{};
                        check_mdbx(mdbx_env_info_ex(env, nullptr, &info, sizeof(info)), "Inspect shared mode");
                        require_durable(info.mi_mode);
                    }
                    // Ordinary opens retain their resize policy only for
                    // unmarked databases. The probe never becomes m_env.
                    open_catalog(env, StorageMode::Unchecked, nullptr);
                }
            }
            const int closed = mdbx_env_close(env);
            if (closed != MDBX_BUSY) env = nullptr;
            check_mdbx(closed, "Failed to close inspection environment");
        }

        // Recheck the catalog on the final handle in initialize(). The caller
        // must keep the path and its format stable across both opens.
        prepare();
        if (!m_config->read_only && (!existing ||
                (policy == OpenPolicy::Default && m_config->storage_mode == StorageMode::Unchecked))) {
            check_mdbx(mdbx_env_set_geometry(env, m_config->size_lower, m_config->size_now,
                       m_config->size_upper, m_config->growth_step, m_config->shrink_threshold,
                       m_config->page_size), "Failed to set environment geometry");
        }
        check_mdbx(open(env_flags, existing || m_config->read_only ? 0 : 0664),
                   "Failed to open environment");
        // MDBX_SYNC_DURABLE is zero. ACCEDE may inherit a weaker mode
        // from another process. Check the final writer before catalog setup.
        if (m_config->sync_durable && !m_config->read_only) {
            unsigned effective = 0;
            check_mdbx(mdbx_env_get_flags(env, &effective), "Inspect effective MDBX flags");
            require_durable(effective);
        }
    }

} // namespace mdbxc
