#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_NODE_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_NODE_HPP_INCLUDED

namespace mdbxc {
namespace sync {
namespace verified {

    /// \brief Experimental single-owner Ordered domain, one scope per environment.
    /// \details The connection, tables, adapters, route cleanup and engine
    /// never escape. Use a new path for a rebuild. No low-level apply, native
    /// mutation, legacy worker, schema migration or in-place restore is admitted.
    /// A cold open validates the complete bounded history and current state
    /// against an independent witness. Incremental rounds reuse that proof
    /// only for this exact fenced pair of live endpoints.
    /// \thread_safety Conditionally thread-safe: serialize construction,
    /// destruction and backup outside activity; peers/authority/hooks must
    /// outlive operations and not re-enter the endpoint.
    class Node final : public Peer {
        using Clock = std::chrono::steady_clock;
        using Lease = Authority::Lease;
        using StringCodec = KeyValueLogicalStringCodec<std::string>;
        using Map = KeyValueTable<std::string, std::string>;
        using Events = KeyOrderedMultiValueTable<std::string, std::string>;
        using MapAdapter = KeyValueTableLogicalAdapter<
            std::string, std::string, StringCodec, StringCodec>;
        using EventAdapter = KeyOrderedMultiValueTableLogicalAdapter<
            std::string, std::string, StringCodec, StringCodec>;
        using Op = Message::Op;

    public:
        /// \brief Create a fresh endpoint or verify an existing one against the authority.
        enum class Open { Create, Existing };

        /// \brief Creates an isolated endpoint or audits an existing one.
        /// \param path Dedicated single-file database. Never a live application DB.
        /// \param scope Expected independent identity and term.
        /// \param local Local ID. The writer is exactly scope.origin.
        /// \param authority Independent durable witness, shared by both roles.
        /// \param open Create requires an unused file path.
        /// \param limits Fixed retention and wire budgets.
        /// \param hook Synchronous fault-injection or diagnostic observer.
        /// \param genesis Optional application snapshot as a single first
        /// frame on a new writer. Written before the endpoint is claimed.
        /// \throws std::exception On missing evidence, unsupported data or I/O.
        Node(const std::string& path, const Scope& scope, const NodeId& local,
             Authority& authority, Open open, const Limits& limits = Limits(),
             Hook hook = Hook(), const std::vector<Mutation>& genesis = {})
            : m_scope(scope), m_local(local), m_session(nonce()), m_authority(authority),
              m_limits(limits), m_hook(std::move(hook)), m_conn(new Connection()) {
            require((open == Open::Create || open == Open::Existing) &&
                    !path.empty() && path.find('\0') == std::string::npos &&
                    !is_zero_sync_id(local) && !is_zero_sync_id(scope.db) &&
                    !is_zero_sync_id(scope.origin) && !is_zero_sync_id(scope.partition) &&
                    !is_zero_sync_id(scope.incarnation) && scope.epoch != 0,
                    Status::Configuration, "missing verified identity");
            require(limits.message_bytes > Message::overhead() + 256u &&
                    limits.message_bytes <= CodecBounds().max_transport_message_bytes &&
                    limits.max_commits > 0 && limits.max_commits <= 10000000u &&
                    limits.history_bytes > 0 && limits.max_operations > 0 &&
                    limits.max_receivers != 0 && limits.max_transfers != 0 &&
                    limits.ttl.count() > 0 && limits.freshness.count() > 0 &&
                    limits.database_bytes >= 1024 * 1024,
                    Status::Configuration, "invalid verified limits");
            m_bounds.max_transport_message_bytes = limits.message_bytes - Message::overhead();
            m_bounds.max_value_len = (std::min)(m_bounds.max_value_len,
                                                 m_bounds.max_transport_message_bytes);
            const auto term = fence(false);
            require(genesis.empty() || (writer() && open == Open::Create),
                    Status::Configuration, "genesis requires a fresh writer");
            if (open == Open::Create) {
                require(is_zero_sync_id(term->owner(local)) && term->floor(local) == 0 &&
                        (!writer() || term->tail() == 0), Status::NewTarget,
                        "fresh endpoint requires an unused identity");
            } else {
                require(!is_zero_sync_id(term->owner(local)), Status::NewTarget,
                        "unknown endpoint or unfinished provision");
            }
            configure(path, open);
            initialize(open, *term);
            if (!genesis.empty()) write(genesis, *term, true);
            // Claim only after an exact reconstruction. A new endpoint
            // invalidates *all* old handshakes for this node in this scope.
            term->claim(m_local, m_session);
            check_owner(*term);
        }

        /// \brief Commits one local, bounded atomic group, not a remote ACK.
        /// \param changes Ordered puts/removes/clears and timeline appends.
        /// \return New local sequence. A failed witness/commit requires audit.
        std::uint64_t commit(const std::vector<Mutation>& changes) {
            require(writer(), Status::Configuration, "replica is read only");
            auto term = fence();
            return write(changes, *term, false);
        }

    private:
        std::uint64_t write(const std::vector<Mutation>& changes, Lease& term, bool genesis) try {
            require(!changes.empty() && changes.size() <= m_bounds.max_ops_per_batch,
                    Status::Limit, "empty or oversized operation count");
            LogicalChangeFrame frame;
            frame.changes.reserve(changes.size());
            std::size_t estimated = 0;
            for (const auto& change : changes) {
                for (const auto* bytes : {&change.key, &change.value}) {
                    check_size("mutation", bytes->size(), m_bounds.max_transport_message_bytes - estimated);
                    estimated += bytes->size();
                }
                frame.changes.push_back(encode(change));
                const auto& encoded = frame.changes.back();
                const auto overhead = encoded.schema.schema_id.size();
                check_size("schema", overhead, m_bounds.max_transport_message_bytes - estimated);
                estimated += overhead;
            }
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            check_tail(txn.handle(), term);
            // Before any publication, measure the actual encoded packet,
            // including the generated frame id. The estimate above bounds
            // input allocations; only the real encoded size admits a commit.
            const CodecBounds staging;
            const auto envelope = m_engine->append_logical_journal(
                txn.handle(), m_scope.db, frame, &staging);
            const auto bytes = LogicalDeliveryEnvelopeCodec::encode(envelope, &staging);
            check_size("encoded MXVO", Message::overhead() + bytes.size(), m_limits.message_bytes);
            budget(envelope, bytes);
            for (const auto& change : frame.changes) {
                const auto result = adapter(change).apply(txn.handle(), change);
                require(result.ok, Status::Storage, result.error.c_str());
            }
            observe(Boundary::BeforeLocal);
            // The external intent precedes MDBX commit. Crash in this gap:
            // a new writer fails closed instead of reusing the sequence.
            term.record(envelope.origin_sequence, bytes);
            require(term.tail() == envelope.origin_sequence &&
                    term.read(envelope.origin_sequence) == bytes,
                    Status::Unverified, "witness did not retain exact bytes");
            if (!genesis) check_owner(term);
            txn.commit();
            account(envelope, bytes);
            observe(Boundary::Local);
            return envelope.origin_sequence;
        } catch (const std::length_error& e) {
            throw Error(Status::Limit, e.what());
        }

    public:
        /// \brief Returns durable local progress in a single reader.
        /// \param receiver Optional projected route on the writer.
        /// \return Durable counters and current local read admission.
        Progress inspect(const NodeId& receiver = NodeId{}) const {
            auto term = fence();
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            Progress progress;
            progress.through = position(txn.handle());
            if (writer() && !is_zero_sync_id(receiver)) {
                LogicalOutboxStore box(m_conn->env_handle());
                progress.acknowledged = box.acknowledged_through(txn.handle(), m_scope.db, receiver);
                progress.projected = box.known_tail(txn.handle(), m_scope.db, receiver);
            }
            progress.ready = readable(*term, progress.through, 0);
            return progress;
        }

        /// \brief Copies the verified local state under one reader.
        /// \param minimum Read-your-write lower bound in this exact term.
        /// \return Owned values and their corresponding durable frontier.
        /// \throws Error If stale, behind, fenced or not admitted.
        View read(std::uint64_t minimum = 0) const {
            auto term = fence();
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            View view;
            view.through = position(txn.handle());
            require(readable(*term, view.through, minimum),
                    Status::Revalidate, "no fresh verified read at requested position");
            m_rows->load(view.rows, txn);
            m_events->load(view.events, txn);
            return view;
        }

        /// \brief Copies an offline recovery fixture, never a proof of freshness.
        /// \param path New destination for the entire environment, not the external witness.
        /// \param options Native copy policy passed to Connection::backup_to().
        /// \note Restoring the file alone does not grant authority to write or serve reads.
        void backup(const std::string& path, const BackupOptions& options = BackupOptions()) {
            auto term = fence();
            m_conn->backup_to(path, options);
        }

        /// \brief Verifies, catches up and confirms even an empty route.
        /// \param receiver Selected independent target ID.
        /// \param peer Direct endpoint or authenticated MXVO transport.
        /// \param limit Maximum new envelopes, zero means through this cut.
        /// \return Progress, or a stop reason. Always inspect durable state on failure.
        Round dispatch(const NodeId& receiver, Peer& peer, std::size_t limit = 0) {
            Round result;
            try {
                require(writer() && receiver != m_local && !is_zero_sync_id(receiver),
                        Status::Configuration, "invalid independent receiver");
                const auto route = select(receiver);
                try {
                    transfer(receiver, *route, peer, limit, result);
                } catch (...) {
                    route->verified = false;
                    release(receiver, *route);
                    throw;
                }
                release(receiver, *route);
            } catch (const Error& e) {
                result.status = e.status();
                result.reason = e.what();
            } catch (const std::length_error& e) {
                result.status = Status::Limit;
                result.reason = e.what();
            } catch (const std::exception& e) {
                result.status = Status::Storage;
                result.reason = e.what();
            }
            return result;
        }

        /// \brief Receives a single MXVO packet, rejecting all older protocols.
        /// \param bytes One bounded packet.
        /// \return Session-bound response. Invalid framing may throw.
        Bytes exchange(const Bytes& bytes) override {
            require(!writer(), Status::Configuration, "cannot deliver to writer");
            const auto request = Message::decode(bytes, m_limits.message_bytes);
            require(!request.reply && request.scope == m_scope && request.receiver == m_local,
                    Status::Configuration, "unexpected scope, epoch or receiver");
            auto ack = request;
            ack.reply = true;
            ack.body.clear();
            ack.target_session = m_session;
            try {
                const auto term = fence();
                receive(request, *term, ack);
            } catch (const Error& e) {
                fail(ack, e.status(), e.what());
            } catch (const std::length_error& e) {
                fail(ack, Status::Limit, e.what());
            } catch (const std::exception& e) {
                fail(ack, Status::Storage, e.what());
            }
            return ack.encode();
        }

    private:
        struct Route {
            bool active = false;
            NodeId session{};
            bool retained = false;
            bool verified = false;
            std::uint64_t through = 0;
            Clock::time_point started;
        };

        Scope m_scope;
        NodeId m_local;
        NodeId m_session;
        Authority& m_authority;
        Limits m_limits;
        Hook m_hook;
        CodecBounds m_bounds;
        std::size_t m_key_limit = 0;
        std::size_t m_event_limit = 0;
        std::shared_ptr<Connection> m_conn;
        std::uint64_t m_generation = 0;
        std::unique_ptr<Map> m_rows;
        std::unique_ptr<Events> m_events;
        std::unique_ptr<MapAdapter> m_map_adapter;
        std::unique_ptr<EventAdapter> m_event_adapter;
        std::unique_ptr<SyncEngine> m_engine;
        std::uint64_t m_bytes = 0;
        std::uint64_t m_ops = 0;
        std::uint64_t m_through = 0;
        bool m_reopened = false;
        std::uint64_t m_at_open = 0;
        std::map<NodeId, std::shared_ptr<Route>> m_routes;
        std::mutex m_directory;
        std::size_t m_transfers = 0;
        NodeId m_source{};
        NodeId m_attempt{};
        std::uint64_t m_cut = 0;
        std::uint64_t m_proved = 0;
        bool m_admitted = false;
        bool m_finished = false;
        bool m_ready = false;
        Clock::time_point m_started;
        Clock::time_point m_confirmed;

        bool writer() const { return m_local == m_scope.origin; }

        static void check_size(const char* layer, std::size_t bytes, std::size_t allowed) {
            if (bytes > allowed)
                throw Error(Status::Limit, std::string(layer) + " bytes=" + std::to_string(bytes) +
                            " limit=" + std::to_string(allowed));
        }

        void observe(Boundary point) const {
            if (m_hook) m_hook(point);
        }

        std::unique_ptr<Lease> fence(bool own = true) const {
            auto lease = m_authority.acquire();
            require(lease && lease->scope() == m_scope, Status::Fenced, "authority term is not current");
            if (own) check_owner(*lease);
            return lease;
        }

        void check_owner(const Lease& term) const {
            require(term.owner(m_local) == m_session &&
                    m_generation == m_conn->environment_generation(),
                    Status::Fenced, "retired endpoint or environment");
        }

        bool readable(const Lease& term, std::uint64_t actual, std::uint64_t minimum) const {
            const auto tail = term.tail();
            if (actual != m_through || actual < minimum || actual > tail) return false;
            if (writer()) return actual == tail;
            return m_ready && term.owner(m_scope.origin) == m_source &&
                term.floor(m_local) == actual && tail - actual <= m_limits.max_lag &&
                Clock::now() - m_confirmed < m_limits.freshness;
        }

#include "state.ipp"
#include "delivery.ipp"
    };

} // namespace verified
} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_NODE_HPP_INCLUDED
