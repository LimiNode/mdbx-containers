#pragma once
#ifndef MDBX_CONTAINERS_HEADER_DETAIL_BASE_TABLE_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_DETAIL_BASE_TABLE_HPP_INCLUDED

/// \file BaseTable.hpp
/// \brief Base class for working with MDBX databases (tables).

#include <cstdint>

#ifndef MDBXC_SYNC_ENABLED
#define MDBXC_SYNC_ENABLED 0
#endif

#include <string>
#include <vector>

namespace mdbxc {

    class TableSequence;
    enum class HashedStoreLayout;

    namespace sync {
        template<class, class, class> class VersionedKeyValueTable;
    }
    
    /// \class BaseTable
    /// \ingroup mdbxc_core
    /// \brief Base class providing common functionality for MDBX database access.
    ///
    /// Opens or creates a table (DBI handle) and offers basic transaction management.
    /// In read-only connections, opens an existing DBI in a read-only
    /// transaction and ignores `MDBX_CREATE`.
    ///
    /// For ordinary table operations, a null optional transaction reuses the
    /// current thread's transaction on this connection or starts a short one.
    /// An explicit handle is borrowed, never committed here. Keep it live on
    /// this thread and roll back a supplied writer if an operation fails.
    /// An inactive or foreign Transaction guard throws std::invalid_argument;
    /// a mutation also requires a writer. Do not pass an ended guard's null
    /// handle to an optional parameter: that would select the implicit path.
    ///
    /// \thread_safety Do not share a wrapper for simultaneous operations
    /// unless its class and operations are qualified in the table API guide.
    /// Otherwise use per-thread wrappers over one Connection or external
    /// synchronization. Never reuse wrappers across disconnect/reconnect.
    /// DBI access through a retired wrapper throws std::invalid_argument;
    /// bounded reads return ReadStatus::InvalidTransaction without a probe.
    ///
    /// \note The DBI handle may be used by separate thread-owned transactions
    /// through separate wrapper instances while the shared Connection lifecycle
    /// remains stable.
    class BaseTable {
        friend class TableSequence;
    public:
        /// \brief Construct the database table accessor.
        /// \details Opens the DBI in its own transaction (a writer on writable
        /// connections, even without `MDBX_CREATE`). The committed handle can
        /// be reused across transactions while the environment stays open.
        /// \param connection Shared MDBX connection.
        /// \param name Name of the table (used as DBI name).
        /// \param flags DBI flags (e.g., MDBX_CREATE).
        /// \throws std::logic_error if this thread already has an active
        /// transaction on the connection.
        explicit BaseTable(std::shared_ptr<Connection> connection,
                        std::string name,
                        MDBX_db_flags_t flags)
            : BaseTable(std::move(connection), std::move(name), flags, nullptr) {}

    private:
        template<class, class, class, HashedStoreLayout> friend class HashedKeyValueStore;
        using DbiPreflight = void (*)(MDBX_txn*, const std::string&, MDBX_db_flags_t);
        using DescribeMap = bool (*)(detail::storage_v1::MapFormat&);
        BaseTable(std::shared_ptr<Connection> connection, std::string name,
                  MDBX_db_flags_t flags, DescribeMap describe, bool checked_only = false,
                  DbiPreflight preflight = nullptr)
            : m_connection(std::move(connection)), m_name(std::move(name)) {
            if (!m_connection) {
                throw std::invalid_argument("BaseTable requires a non-null Connection");
            }
            if (is_reserved_dbi_name(m_name)) {
                throw std::invalid_argument(
                    "MDBX Containers table name uses reserved internal prefix '_mdbxc_'");
            }
            bool read_only = m_connection->is_read_only();
            MDBX_db_flags_t open_flags = read_only
                ? static_cast<MDBX_db_flags_t>(flags & ~MDBX_CREATE)
                : flags;
            auto txn = m_connection->transaction(
                read_only ? TransactionMode::READ_ONLY : TransactionMode::WRITABLE
            );
            m_generation = m_connection->environment_generation();
            if (checked_only && !m_connection->checked_storage())
                throw MdbxException("MXCT: codec contract needs checked storage", MDBX_INCOMPATIBLE);
            if (m_connection->checked_storage()) {
                detail::storage_v1::MapFormat format;
                detail::storage_v1::require(describe && describe(format), "MXCT: unsupported table or codec");
                m_association = m_connection->bind_checked_map(m_name, txn, open_flags, format, false, m_dbi);
                m_builtin_order = true;
            } else if (!detail::valid_native_name(m_name)) {
                throw std::invalid_argument("Table name must be nonempty and contain no NUL");
            } else if (m_connection->m_config->track_table_bindings) {
                m_connection->bind_table(m_name, txn, open_flags, false, m_dbi, &m_builtin_order);
            } else {
                if (preflight) preflight(txn.handle(), m_name, open_flags);
                check_mdbx(mdbx_dbi_open(txn.handle(), m_name.c_str(), open_flags, &m_dbi),
                           "Failed to open table");
            }
            unsigned dbi_flags = 0, state = 0;
            check_mdbx(
                mdbx_dbi_flags_ex(txn.handle(), m_dbi, &dbi_flags, &state),
                "Failed to read table flags"
            );
            // This constructor owns the entire transaction. Only a fresh
            // default bind or tracked provenance proves the active comparator.
            if (state & MDBX_DBI_FRESH) m_builtin_order = true;
            m_dbi_flags = static_cast<std::uint32_t>(dbi_flags);
            txn.commit();
        }
        
        detail::storage_v1::Association m_association;
        void verify_storage(MDBX_txn* txn) const {
            if (!m_connection->checked_storage()) return;
            if (!txn || txn != thread_txn() || (mdbx_txn_flags(txn) & MDBX_TXN_BLOCKED))
                throw std::invalid_argument("MXCT: active managed transaction required");
            m_connection->m_catalog.verify(txn, m_name, m_association, m_dbi);
        }

    public:
        /// \brief Releases this wrapper's shared ownership of the connection.
        virtual ~BaseTable() = default;
        
        /// \brief True while this table belongs to the current open environment.
        /// \return Current binding status, not a reservation against disconnect.
        bool is_connected() const {
            return has_current_binding() && m_connection->is_connected();
        }

        /// \brief Connects to the MDBX environment if not already connected.
        /// \note Opens the connection only. It cannot rebind a retired table.
        /// \throws MdbxException if connection fails.
        /// \warning Lifecycle-only. Do not call concurrently with table
        /// operations or active transactions.
        void connect() {
            m_connection->connect();
        }

        /// \brief Disconnects the MDBX environment.
        /// \throws MdbxException if closing the environment fails.
        /// \warning Lifecycle-only. Do not call concurrently with table
        /// operations or active transactions.
        void disconnect() {
            require_current_binding();
            m_connection->disconnect();
        }
        
        /// \brief Begins a manual transaction (must be committed or rolled back later).
        /// \param mode The transaction mode (default: WRITABLE).
        /// \throws std::logic_error If the calling thread already has a transaction.
        /// \throws MdbxException On a native begin failure.
        void begin(TransactionMode mode = TransactionMode::WRITABLE) {
            require_current_binding();
            m_connection->begin(mode);
        }

        /// \brief Commits the current manual transaction.
        /// \throws std::logic_error If no manual transaction exists on this thread.
        /// \throws MdbxException On a native commit or reset failure.
        void commit() {
            require_current_binding();
            m_connection->commit();
        }

        /// \brief Rolls back the current manual transaction.
        /// \throws std::logic_error If no manual transaction exists on this thread.
        /// \throws MdbxException On a native rollback or reset failure.
        void rollback() {
            require_current_binding();
            m_connection->rollback();
        }
        
        /// \brief Executes an operation inside an automatic transaction.
        /// \details Starts a new transaction, commits on normal return and
        /// attempts rollback before propagating an exception from the callback.
        /// \tparam Func Nullary callable; its return value is ignored.
        /// \param operation Called synchronously. Do not end the transaction inside it.
        /// \param mode The transaction mode (default: WRITABLE).
        /// \throws std::logic_error If a transaction is already active on this thread.
        template<typename Func>
        void execute_in_transaction(Func operation, TransactionMode mode = TransactionMode::WRITABLE) {
            require_current_binding();
            auto txn = m_connection->transaction(mode);
            try {
                operation();
                txn.commit();
            } catch(...) {
                try {
                    txn.rollback();
                } catch(...) {}
                throw;
            }
        }

        /// \brief Returns the MDBX DBI name used by this table wrapper.
        /// \return Reference to the wrapper's name. Copy it before replacing the wrapper.
        const std::string& dbi_name() const noexcept {
            return m_name;
        }

        /// \brief Returns the persistent MDBX flags of this table DBI.
        /// \return Flags cached at bind time; they do not identify the physical codec.
        std::uint32_t dbi_flags() const noexcept {
            return m_dbi_flags;
        }

        /// \brief Returns the shared MDBX connection used by this table wrapper.
        /// \return A shared owner. This does not pin the environment open.
        std::shared_ptr<Connection> connection() const {
            return m_connection;
        }

    private:
        template<class, class, class> friend class KeyValueTable;
        template<class> friend class ValueTable;
        template<class, class, class> friend class sync::VersionedKeyValueTable;
        friend class VectorStore;
        /// Internal construction during strict schema initialization.
        BaseTable() = default;

        static void require_schema_transaction(const std::shared_ptr<Connection>& conn,
                                               const Transaction& txn, bool create) {
            if (!conn || !conn->owns_active_transaction(txn) || detail::bounded_read_in_progress() ||
                txn.mode() != (create ? TransactionMode::WRITABLE : TransactionMode::READ_ONLY))
                throw std::invalid_argument("Invalid transaction for table initialization");
        }

        // Only used on a private, provisional wrapper after guard validation.
        // The create path validates the writer outside the abort-only region.
        void prepare_schema_binding(std::shared_ptr<Connection> conn, const std::string& name,
                                    MDBX_db_flags_t flags) {
            if (!detail::valid_native_name(name) || is_reserved_dbi_name(name))
                throw std::invalid_argument("Invalid application table name");
            m_connection = std::move(conn);
            m_generation = m_connection->environment_generation();
            m_name = name;
            m_dbi_flags = flags;
        }

        void bind_catalog_table(const Transaction& txn, bool create, DescribeMap describe) {
            detail::storage_v1::MapFormat format;
            detail::storage_v1::require(m_connection->checked_storage() && describe(format),
                                        "MXCT: unsupported table or codec");
            const auto flags = static_cast<MDBX_db_flags_t>(m_dbi_flags);
            m_association = m_connection->bind_checked_map(
                m_name, txn, create ? flags | MDBX_CREATE : flags, format, create, m_dbi);
            m_builtin_order = true;
        }

    protected:
        // Never allow assignment through a public BaseTable& to change
        // the binding under a differently typed wrapper.
        BaseTable& operator=(const BaseTable&) = default;
        using CursorGuard = detail::MdbxCursorGuard;

        std::shared_ptr<Connection>  m_connection;   ///< Shared connection to MDBX environment.
        std::uint64_t                m_generation{}; ///< Environment generation of the DBI.
        MDBX_dbi                     m_dbi{};         ///< DBI handle for the opened table.
        std::uint32_t                m_dbi_flags{};   ///< Persistent MDBX DBI flags for sync capture.
        std::string                  m_name;          ///< DBI name (used for sync capture).
        bool                         m_builtin_order = false;

        bool has_current_binding() const noexcept {
            return m_generation == m_connection->environment_generation();
        }

        void require_current_binding() const {
            m_connection->require_table_generation(m_generation);
        }

        /// \brief Returns the transaction bound to the current thread, if any.
        /// \return Pointer to the MDBX transaction or nullptr.
        MDBX_txn* thread_txn() const {
                return m_connection->thread_txn();
        }

        /// \brief Validate an explicit guard before entering the nullable raw API.
        /// An ended writer has a null handle (the implicit-transaction sentinel),
        /// while a reset reader can still have a non-null handle.
        static MDBX_txn* checked_managed_txn(const Connection& connection,
                                             const Transaction& txn,
                                             TransactionMode required) {
            if (!connection.owns_active_transaction(txn)) {
                throw std::invalid_argument(
                    "Expected an active transaction for this connection and thread");
            }
            if (required == TransactionMode::WRITABLE && txn.mode() != TransactionMode::WRITABLE) {
                throw std::invalid_argument("Expected a writable transaction");
            }
            return txn.handle();
        }

        MDBX_txn* checked_read_txn(const Transaction& txn) const {
            return checked_managed_txn(*m_connection, txn, TransactionMode::READ_ONLY);
        }

        MDBX_txn* checked_write_txn(const Transaction& txn) const {
            return checked_managed_txn(*m_connection, txn, TransactionMode::WRITABLE);
        }

        /// \brief Validates a caller-supplied transaction for this table env.
        MDBX_txn* checked_external_txn(MDBX_txn* txn) const {
            require_current_binding();
            MDBX_txn* checked = checked_txn_env(
                txn,
                m_connection->env_handle(),
                "BaseTable external transaction");
            verify_storage(checked);
#       if MDBXC_SYNC_ENABLED
            if (m_connection->checked_storage()) return checked; // MXCT refuses all capture.
            m_connection->ensure_sync_capture_txn_supported(
                checked, "BaseTable external transaction");
            m_connection->ensure_sync_dbi_external_txn_supported(
                checked, m_name, "BaseTable external transaction");
#       endif
            return checked;
        }

        /// \brief Runs an action in an external, thread-bound, or automatic transaction.
        /// \tparam F Callable type accepting `MDBX_txn*`.
        /// \param action Action to execute.
        /// \param mode Transaction mode used when an automatic transaction is required.
        /// \param txn Optional caller-supplied transaction.
        template<typename F>
        void with_transaction(F&& action,
                              TransactionMode mode = TransactionMode::WRITABLE,
                              MDBX_txn* txn = nullptr) const {
            if (mode == TransactionMode::WRITABLE) detail::reject_mapped_read_reentry();
            if (txn) {
                action(checked_external_txn(txn));
                return;
            }
            require_current_binding();
            txn = thread_txn();
            if (txn) {
                verify_storage(txn);
                action(txn);
                return;
            }

            auto txn_guard = m_connection->transaction(mode);
            try {
                verify_storage(txn_guard.handle());
                action(txn_guard.handle());
                txn_guard.commit();
            } catch (...) {
                try { txn_guard.rollback(); } catch (...) {}
                throw;
            }
        }
        
        /// \brief Gets the raw DBI handle.
        /// \return DBI handle for the opened table.
        MDBX_dbi handle() const {
            require_current_binding();
            return m_dbi;
        }

        /// \brief Throws when a duplicate value exceeds the configured proactive limit.
        /// \param value Duplicate value that will be written into an MDBX_DUPSORT DBI.
        void check_dupsort_value_size(const MDBX_val& value) const {
            const int64_t limit = m_connection->max_dupsort_value_size();
            if (limit > 0 && value.iov_len > static_cast<std::size_t>(limit)) {
                throw std::length_error(
                    "MDBX_DUPSORT duplicate value is too large. "
                    "Use a large-value layout or increase Config::max_dupsort_value_size."
                );
            }
        }

#       if MDBXC_SYNC_ENABLED
        /// \brief Copies an MDBX value/key buffer before MDBX can invalidate it.
        static std::vector<std::uint8_t> capture_bytes(const MDBX_val& val) {
            if (val.iov_len == 0) {
                return std::vector<std::uint8_t>();
            }
            const std::uint8_t* begin = static_cast<const std::uint8_t*>(val.iov_base);
            return std::vector<std::uint8_t>(begin, begin + val.iov_len);
        }

        /// \brief Records a successful write from already-stable owned bytes.
        /// \param txn Active transaction containing the write.
        /// \param op_type Captured operation type.
        /// \param storage_key Encoded key. Stage mapped cursor keys before deletion.
        /// \param value Encoded value.
        void record_op(MDBX_txn* txn,
                       sync::ChangeOpType op_type,
                       const std::vector<std::uint8_t>& storage_key,
                       const std::vector<std::uint8_t>& value) const {
            record_op_impl(txn, op_type, storage_key, value);
        }

        /// \brief Records from buffers still valid after the successful write.
        /// \param txn Active transaction containing the write.
        /// \param op_type Captured operation type.
        /// \param storage_key Encoded key view.
        /// \param value Encoded value view, or empty for deletion.
        /// \warning Do not pass an invalidated cursor buffer.
        void record_op_from_views(MDBX_txn* txn,
                                  sync::ChangeOpType op_type,
                                  const MDBX_val& storage_key,
                                  const MDBX_val& value) const {
            record_op_impl(txn, op_type, storage_key, value);
        }

        void record_logical_insert(MDBX_txn* txn,
                                   const void* key,
                                   const void* value) const {
            m_connection->record_logical_dbi_insert(txn, m_name, key, value);
        }

        void record_logical_erase_key(MDBX_txn* txn, const void* key) const {
            m_connection->record_logical_dbi_erase_key(txn, m_name, key);
        }

        void record_logical_erase_all_values(MDBX_txn* txn,
                                             const void* key,
                                             const void* value) const {
            m_connection->record_logical_dbi_erase_all_values(
                txn, m_name, key, value);
        }

        void record_logical_erase_one_value(MDBX_txn* txn,
                                            const void* key,
                                            const void* value) const {
            m_connection->record_logical_dbi_erase_one_value(
                txn, m_name, key, value);
        }

        void record_logical_clear(MDBX_txn* txn) const {
            m_connection->record_logical_dbi_clear(txn, m_name);
        }

        // A grouped logical erase is recorded only once, after the last
        // matching row. A failed scan must not publish just a partial erase.
        void fail_partial_logical_erase(MDBX_txn* txn) const noexcept {
            try {
                if (txn != thread_txn() || !m_connection->is_sync_logical_dbi(txn, m_name)) return;
            } catch (...) {
                // Unable to rule out a required binding: fail closed.
            }
            m_connection->mark_sync_capture_failed(txn);
        }

        void ensure_logical_operation_supported(MDBX_txn* txn,
                                                const char* operation) const {
            m_connection->ensure_logical_dbi_operation_supported(
                txn, m_name, operation);
        }

    private:
        static const std::vector<std::uint8_t>& capture_field(
                const std::vector<std::uint8_t>& bytes) noexcept {
            return bytes;
        }

        static std::vector<std::uint8_t> capture_field(const MDBX_val& view) {
            return capture_bytes(view);
        }

        template<class Bytes>
        void record_op_impl(MDBX_txn* txn, sync::ChangeOpType op_type,
                            const Bytes& storage_key, const Bytes& value) const {
            if (m_connection->checked_storage()) return; // No sync stores in the checked inventory.
            try {
                if (m_connection->is_read_only()) return;
                m_connection->validate_sync_dbi_write(txn, m_name, op_type);
                if (m_connection->sync_capture_suppressed(txn)) return;
                sync::ISyncCaptureSink* sink = m_connection->sync_capture();
                if (sink == nullptr) return;
                sync::ChangeOp op;
                op.op_type = op_type;
                op.dbi_flags = m_dbi_flags;
                op.dbi_name = m_name;
                op.storage_key = capture_field(storage_key);
                op.value = capture_field(value);
                sink->record_change_op(txn, op);
            } catch (...) {
                // A failed copy can leave the mutation present but unrecorded.
                m_connection->mark_sync_capture_failed(txn);
                throw;
            }
        }
#       endif
    };
    
}; // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_DETAIL_BASE_TABLE_HPP_INCLUDED
