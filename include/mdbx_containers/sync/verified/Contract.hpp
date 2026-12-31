#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_CONTRACT_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_CONTRACT_HPP_INCLUDED

namespace mdbxc {
namespace sync {
namespace verified {

    using Bytes = std::vector<std::uint8_t>;

    /// \brief Identity of both maps and their one authoritative writer.
    /// \details A new writer term or a replaced map requires a new contract
    /// and a separate environment. Never derive these values from a backup.
    struct Scope {
        DbId db{};
        NodeId origin{};
        NodeId partition{};
        NodeId incarnation{};
        std::uint64_t epoch = 0;

        bool operator==(const Scope& other) const {
            return db == other.db && origin == other.origin &&
                partition == other.partition && incarnation == other.incarnation &&
                epoch == other.epoch;
        }
    };

    /// \brief Independent, append-only authority for a single scope.
    /// \details Implementations must serialize one scope (including role
    /// changes) and fence every former owner. A lease holds that fence through
    /// the local commit; it must NOT expire or be revoked underneath its
    /// holder. No network I/O, managed MDBX calls or re-entry from lease
    /// methods. Acquisition may wait: it runs before transaction admission.
    /// The external copy is NOT restored together with either MDBX file.
    class Authority {
    public:
        class Lease {
        public:
            virtual ~Lease() {}
            /// \brief Returns the externally appointed writer term and scope.
            virtual Scope scope() const = 0;
            /// \brief Returns the current process nonce or zero for no owner.
            virtual NodeId owner(const NodeId& node) const = 0;
            /// \brief Registers a new process after a complete local audit.
            /// \details Only the externally authorized node may take over.
            /// Invalidate its old process atomically, including after a crash.
            virtual void claim(const NodeId& node, const NodeId& session) = 0;
            /// \brief Returns the independently recorded receiver floor.
            virtual std::uint64_t floor(const NodeId& node) const = 0;
            /// \brief Monotonically seals a verified durable receiver prefix.
            virtual void confirm(const NodeId& node, std::uint64_t through) = 0;
            /// \brief Records a live receiver's exact admission, durable apply
            /// or completed publication for this protected attempt.
            virtual void acknowledge(const NodeId& node, const NodeId& attempt,
                                     std::uint64_t through, bool published) = 0;
            /// \brief Checks the live receipt. A bare transport response is
            /// never sufficient to delete a pending envelope or report success.
            virtual bool matches(const NodeId& node, const NodeId& attempt,
                                 std::uint64_t through, bool published) const = 0;
            /// \brief Returns the number of complete, immutable envelopes.
            virtual std::uint64_t tail() const = 0;
            /// \brief Reads one canonical, independently retained envelope.
            /// \param index One-based sequence in the current term.
            /// \return Exact bytes; missing evidence must throw.
            virtual Bytes read(std::uint64_t index) const = 0;
            /// \brief Durably records one intent, strictly at tail + 1.
            /// \param index One-based sequence to append.
            /// \param envelope Encoded journal entry; copy before returning.
            /// \warning An interrupted writer may leave the witness ahead of
            /// the DB. Do not truncate it. Reconcile offline in a fresh term.
            virtual void record(std::uint64_t index, const Bytes& envelope) = 0;
        };
        virtual ~Authority() {}
        /// \brief Acquires a non-transferable, local commit fence.
        /// \return Owning guard; throw or return null if no term is current.
        virtual std::unique_ptr<Lease> acquire() = 0;
    };

    /// \brief Limits for the entire retained history, not a pruning policy.
    struct Limits {
        std::uint32_t message_bytes = 4u * 1024u * 1024u;
        std::uint64_t history_bytes = 64u * 1024u * 1024u;
        std::uint64_t max_commits = 100000u;
        std::uint64_t max_operations = 1000000u;
        std::int64_t database_bytes = 512ll * 1024 * 1024;
        std::size_t max_receivers = 16u;
        std::size_t max_transfers = 4u;
        std::chrono::milliseconds ttl = std::chrono::minutes(5);
        std::chrono::milliseconds freshness = std::chrono::seconds(30);
        std::uint64_t max_lag = 0u;
    };

    enum class Status : std::uint8_t {
        Complete, CatchingUp, Revalidate, Configuration, Unverified,
        NewTarget, Fenced, Limit, Transport, Busy, Unsupported, Reopen, Storage
    };

    /// \brief One stopped or incomplete boundary. Retry only Transport or Busy,
    /// with a bounded policy. Revalidate requires a new handshake.
    class Error : public std::runtime_error {
    public:
        Error(Status status, const std::string& reason)
            : std::runtime_error(reason), m_status(status) {}
        Status status() const noexcept { return m_status; }
    private:
        Status m_status;
    };

    inline void require(bool condition, Status status, const char* message) {
        if (!condition) throw Error(status, message);
    }

    /// \brief One ordered change to the string map or append-only timeline.
    struct Mutation {
        enum class Type { Put, Remove, Clear, Append };
        Type type;
        std::string key, value;
    };

    /// \brief Observable commit boundaries for supervised shutdown tests.
    /// \details Hooks run synchronously under the fence. Never re-enter,
    /// release the fence or invoke a network operation from a hook.
    enum class Boundary { BeforeLocal, Local, BeforeApply, Applied, AckReceived, Cleaned };
    using Hook = std::function<void(Boundary)>;

    /// \brief Copied data at one confirmed read position.
    struct View {
        std::uint64_t through = 0;
        std::map<std::string, std::string> rows;
        std::vector<std::pair<std::string, std::string>> events;
    };

    struct Progress {
        std::uint64_t through = 0; ///< Local commit (writer) or durable apply (receiver).
        std::uint64_t acknowledged = 0; ///< Last route prefix cleaned up at the writer.
        std::uint64_t projected = 0; ///< Last sequence projected to this route.
        bool ready = false; ///< Local read admission only; never inferred from ACK.
    };

    struct Round {
        Status status = Status::Unverified;
        std::uint64_t through = 0; ///< Last proved position in this exchange (inspect after error).
        std::uint64_t sent = 0; ///< Successful data pages, excluding proof requests.
        std::uint64_t proved = 0; ///< Marker pages checked in a cold handshake.
        std::string reason;
    };

    /// \brief A complete request/response transport. Authenticate the endpoint
    /// before accepting its response; this protocol does not authenticate peers.
    class Peer {
    public:
        virtual ~Peer() {}
        /// \brief Exchanges one bounded message.
        /// \param request Borrowed only for the duration of this call.
        /// \return Exactly one response, or throw on transport failure.
        virtual Bytes exchange(const Bytes& request) = 0;
    };

    inline NodeId nonce() {
        NodeId id{};
        mdbxc::detail::os_random_bytes(id.data(), id.size());
        require(!is_zero_sync_id(id), Status::Storage, "zero session nonce");
        return id;
    }

    inline std::string hex_id(const NodeId& id) {
        const char* digits = "0123456789abcdef";
        std::string out;
        for (auto byte : id) {
            out += digits[byte >> 4];
            out += digits[byte & 15u];
        }
        return out;
    }

} // namespace verified
} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_CONTRACT_HPP_INCLUDED
