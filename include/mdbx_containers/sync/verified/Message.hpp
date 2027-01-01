#pragma once
#ifndef MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_MESSAGE_HPP_INCLUDED
#define MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_MESSAGE_HPP_INCLUDED

namespace mdbxc {
namespace sync {
namespace verified {

    /// \brief Experimental MXVO/1. This is not a LogicalDeliveryRequest.
    /// \details One envelope per proof or data page. Replies echo the full
    /// request identity, including a fresh per-round challenge and the
    /// requested position. No in-band negotiation with older protocols.
    struct Message {
        enum class Op : std::uint8_t { Hello, Prove, Admit, Deliver, Finish };
        Op op = Op::Hello;
        bool reply = false;
        Status status = Status::Complete;
        Scope scope;
        NodeId receiver{};
        NodeId source_session{};
        NodeId target_session{};
        NodeId attempt{};
        std::uint64_t position = 0;
        std::uint64_t cut = 0;
        std::uint64_t through = 0;
        std::uint32_t limit = 0;
        Bytes body;

        static std::uint32_t overhead() { return 8u + 8u * 16u + 4u * 8u + 2u * 4u; }

        void validate(std::uint32_t budget) const {
            require(limit == budget && limit >= overhead() && body.size() <= limit - overhead(),
                    Status::Limit, "MXVO packet exceeds negotiated size or limit mismatch");
            require(static_cast<unsigned>(op) <= static_cast<unsigned>(Op::Finish) &&
                    static_cast<unsigned>(status) <= static_cast<unsigned>(Status::Storage),
                    Status::Unsupported, "MXVO unknown operation or status");
            require(receiver != scope.origin && !is_zero_sync_id(receiver) &&
                    !is_zero_sync_id(source_session) && !is_zero_sync_id(attempt) &&
                    (op == Op::Hello || !is_zero_sync_id(target_session)),
                    Status::Configuration, "MXVO invalid route or session");
            if (reply) {
                require(status == Status::Complete ? body.empty() : body.size() <= 256u,
                        Status::Unverified, "MXVO invalid reply body");
            } else {
                const bool needs_body = op == Op::Prove || op == Op::Deliver;
                require(status == Status::Complete && through == 0u &&
                        needs_body == !body.empty() && position <= cut,
                        Status::Unverified, "MXVO unexpected request fields");
            }
        }

        Bytes encode() const {
            validate(limit);
            Bytes out{'M', 'X', 'V', 'O', 1u, static_cast<std::uint8_t>(op),
                      static_cast<std::uint8_t>(reply), static_cast<std::uint8_t>(status)};
            out.reserve(overhead() + body.size());
            for (const NodeId* id : {&scope.db, &scope.origin, &scope.partition,
                                     &scope.incarnation, &receiver, &source_session,
                                     &target_session, &attempt})
                out.insert(out.end(), id->begin(), id->end());
            detail::append_u64_le(out, scope.epoch);
            detail::append_u64_le(out, position);
            detail::append_u64_le(out, cut);
            detail::append_u64_le(out, through);
            detail::append_u32_le(out, limit);
            detail::append_blob_payload(out, body, "MXVO");
            return out;
        }

        static Message decode(const Bytes& data, std::uint32_t budget) {
            require(data.size() <= budget, Status::Limit, "MXVO oversized packet");
            require(data.size() >= overhead() && std::memcmp(data.data(), "MXVO", 4) == 0 &&
                    data[4] == 1u && data[6] <= 1u, Status::Unsupported, "expected MXVO/1");
            require(detail::read_u32_le(data.data() + overhead() - 4u) == data.size() - overhead(),
                    Status::Unverified, "MXVO malformed body length");
            detail::BlobPayloadCursor cur(data);
            cur.read_u64_le("MXVO");
            Message out;
            out.op = static_cast<Op>(data[5]);
            out.reply = data[6] != 0u;
            out.status = static_cast<Status>(data[7]);
            for (NodeId* id : {&out.scope.db, &out.scope.origin, &out.scope.partition,
                               &out.scope.incarnation, &out.receiver, &out.source_session,
                               &out.target_session, &out.attempt})
                *id = make_node_id(cur.read_bytes(id->size(), "MXVO").data());
            out.scope.epoch = cur.read_u64_le("MXVO");
            out.position = cur.read_u64_le("MXVO");
            out.cut = cur.read_u64_le("MXVO");
            out.through = cur.read_u64_le("MXVO");
            out.limit = cur.read_u32_le("MXVO");
            out.body = cur.read_blob("MXVO");
            cur.ensure_end("MXVO");
            out.validate(budget);
            return out;
        }

        /// \brief Sends one request, accepting only a successful matching reply.
        /// \param peer Authenticated transport for this route.
        /// \return Session-bound response with a valid position.
        Message send(Peer& peer) const { return checked_reply(peer, false); }

    private:
        friend class Node;
        // Only Node can independently verify a non-publishing Finish receipt.
        Message checked_reply(Peer& peer, bool progress) const {
            Bytes bytes;
            const auto request = encode();
            try {
                bytes = peer.exchange(request);
            } catch (const Error&) {
                throw;
            } catch (const std::length_error& e) {
                throw Error(Status::Limit, e.what());
            } catch (const std::bad_alloc&) {
                throw;
            } catch (const std::exception& e) {
                throw Error(Status::Transport, e.what());
            }
            const auto ack = decode(bytes, limit);
            require(ack.reply && ack.scope == scope && ack.op == op &&
                    ack.position == position && ack.cut == cut && ack.receiver == receiver &&
                    ack.source_session == source_session && ack.attempt == attempt &&
                    !is_zero_sync_id(ack.target_session) &&
                    (is_zero_sync_id(target_session) || ack.target_session == target_session),
                    Status::Unverified, "MXVO foreign or stale response");
            if (ack.status != Status::Complete &&
                !(progress && op == Op::Finish && ack.status == Status::CatchingUp && ack.body.empty()))
                throw Error(ack.status, std::string(ack.body.begin(), ack.body.end()));
            require(ack.through <= cut && (op == Op::Hello || ack.through == position),
                    Status::Unverified, "MXVO unproven acknowledgement");
            return ack;
        }
    };

} // namespace verified
} // namespace sync
} // namespace mdbxc

#endif // MDBX_CONTAINERS_HEADER_SYNC_VERIFIED_MESSAGE_HPP_INCLUDED
