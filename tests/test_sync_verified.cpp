#include <mdbx_containers/sync/verified.hpp>
#include <mdbx_containers/sync/logical.hpp>
#include <mdbx_containers/common/backup.hpp>
#include "test_assert.hpp"

#include <algorithm>
#include <condition_variable>
#include <iostream>
#include <thread>

namespace {
namespace vo = mdbxc::sync::verified;
using mdbxc::sync::NodeId;
using vo::Bytes;
using vo::Mutation;
using vo::Message;
using vo::Node;
using vo::Scope;
using vo::Status;
using Type = Mutation::Type;
using Open = Node::Open;
using Op = Message::Op;
using Envelope = mdbxc::sync::LogicalDeliveryEnvelope;
using Codec = mdbxc::sync::LogicalDeliveryEnvelopeCodec;

NodeId id(std::uint8_t v) {
    NodeId result{};
    result.fill(v);
    return result;
}

Scope descriptor(std::uint8_t partition = 1u) {
    Scope s;
    s.db = id(8);
    s.origin = id(9);
    s.partition = id(partition);
    s.incarnation = id(10);
    s.epoch = 3;
    return s;
}

// A deterministic stand-in for an independent supervisor, never backed up
// with either node. The same lock guards revocation and each MDBX commit.
struct Witness : vo::Authority {
    Scope appointed;
    std::mutex lock;
    std::map<NodeId, NodeId> owners;
    std::map<NodeId, std::uint64_t> floors;
    struct Receipt {
        NodeId nonce;
        std::uint64_t position;
        bool published;
    };
    std::map<NodeId, Receipt> receipts;
    std::vector<Bytes> history;
    std::uint64_t missing = 0;
    bool available = true;
    explicit Witness(const Scope& s) : appointed(s) {}
    struct Guard : Lease {
        Witness& state;
        std::unique_lock<std::mutex> serial;
        explicit Guard(Witness& w) : state(w), serial(w.lock) {}
        Scope scope() const override { return state.appointed; }
        std::uint64_t tail() const override { return state.history.size(); }
        Bytes read(std::uint64_t i) const override {
            if (i == state.missing) throw vo::Error(Status::NewTarget, "retention lost");
            return state.history.at(i - 1);
        }
        NodeId owner(const NodeId& node) const override { return state.owners[node]; }
        void claim(const NodeId& node, const NodeId& nonce) override {
            state.owners[node] = nonce;
            state.receipts.erase(node);
        }
        void acknowledge(const NodeId& node, const NodeId& attempt,
                         std::uint64_t i, bool published) override {
            state.receipts[node] = Receipt{attempt, i, published};
        }
        bool matches(const NodeId& node, const NodeId& attempt,
                     std::uint64_t i, bool published) const override {
            if (!state.receipts.count(node)) return false;
            const auto& r = state.receipts.at(node);
            return r.nonce == attempt && r.position == i && r.published == published;
        }
        std::uint64_t floor(const NodeId& node) const override { return state.floors[node]; }
        void confirm(const NodeId& node, std::uint64_t i) override {
            MDBXC_TEST_ASSERT(state.floors[node] <= i && i <= tail());
            state.floors[node] = i;
        }
        void record(std::uint64_t i, const Bytes& bytes) override {
            MDBXC_TEST_ASSERT(tail() + 1 == i);
            state.history.push_back(bytes);
        }
    };
    std::unique_ptr<Lease> acquire() override {
        if (!available) return {};
        return std::unique_ptr<Lease>(new Guard(*this));
    }
};

template<class Action>
void refuses(Action action) {
    try { action(); } catch (const std::exception&) { return; }
    throw std::runtime_error("expected verified operation to fail");
}

void completed(const vo::Round& result) {
    if (result.status != Status::Complete)
        throw std::runtime_error("dispatch failed: " + result.reason);
}

template<class Action>
void rejects(Status status, Action action) {
    try { action(); } catch (const vo::Error& e) {
        MDBXC_TEST_ASSERT(e.status() == status);
        return;
    }
    throw std::runtime_error("expected specific rejection");
}

struct Link : vo::Peer {
    using Send = std::function<Bytes(Message)>;
    Send send;
    std::size_t calls = 0;
    explicit Link(Send fn) : send(std::move(fn)) {}
    Bytes exchange(const Bytes& data) override {
        ++calls;
        return send(Message::decode(data, vo::Limits().message_bytes));
    }
};

std::shared_ptr<mdbxc::Connection> offline(const std::string& path, bool read_only = true) {
    mdbxc::Config cfg;
    cfg.pathname = path;
    cfg.max_dbs = 16;
    cfg.read_only = read_only;
    cfg.relative_to_exe = false;
    return mdbxc::Connection::create(cfg);
}

std::vector<Bytes> pending(const std::string& path, const Scope& s, const NodeId& peer) {
    const auto connection = offline(path);
    auto txn = connection->transaction(mdbxc::TransactionMode::READ_ONLY);
    mdbxc::sync::LogicalOutboxStore box(connection->env_handle());
    std::vector<Bytes> result;
    box.for_each_pending(txn.handle(), s.db, peer, [&result](const Envelope& e) {
        result.push_back(Codec::encode(e));
    });
    return result;
}

void admission_and_resume() {
    const Scope s = descriptor();
    Witness w(s);
    const auto target = id(20u);
    vo::Limits single_route;
    single_route.max_receivers = 1;
    Node source("origin", s, s.origin, w, Open::Create, single_route);
    MDBXC_TEST_ASSERT(source.commit({{Type::Put, "a", std::string("b\0c", 3)}}) == 1);
    source.commit({{Type::Append, "x", "q"}, {Type::Append, "x", "q"}});
    {
        Node replica("receiver", s, target, w, Open::Create);
        refuses([&replica]() { replica.read(); });
        const auto clone = source.dispatch(s.origin, source);
        MDBXC_TEST_ASSERT(clone.status == Status::Configuration);
        MDBXC_TEST_ASSERT(source.inspect(s.origin).projected == 0);
        // A typo before the first handshake cannot consume the sole route.
        const auto unknown = id(123u);
        MDBXC_TEST_ASSERT(source.dispatch(unknown, replica).status == Status::Configuration);
        MDBXC_TEST_ASSERT(source.inspect(unknown).projected == 0);
        const auto first = source.dispatch(target, replica, 1);
        MDBXC_TEST_ASSERT(first.status == Status::CatchingUp && first.through == 1);
        const auto last = source.dispatch(target, replica, 1);
        MDBXC_TEST_ASSERT(last.status == Status::Reopen && last.through == 2);
        MDBXC_TEST_ASSERT(!replica.inspect().ready && source.inspect(target).acknowledged == 2);
    }
    {
        Node replica("receiver", s, target, w, Open::Existing);
        MDBXC_TEST_ASSERT(!replica.inspect().ready);
        const auto proof = source.dispatch(target, replica);
        completed(proof);
        MDBXC_TEST_ASSERT(proof.proved == 2 && proof.sent == 0);
        const auto data = replica.read(2);
        MDBXC_TEST_ASSERT(data.rows.at("a") == std::string("b\0c", 3));
        MDBXC_TEST_ASSERT(data.events.size() == 2 && data.events[0] == data.events[1]);
        refuses([&replica]() { replica.read(3); });
        const auto pulse = source.dispatch(target, replica);
        completed(pulse);
        MDBXC_TEST_ASSERT(pulse.sent == 0 && pulse.proved == 0);
        source.commit({{Type::Remove, "a", ""}, {Type::Put, "p", "v"}});
        MDBXC_TEST_ASSERT(!replica.inspect().ready);
        completed(source.dispatch(target, replica));
        MDBXC_TEST_ASSERT(replica.read().rows == source.read().rows);
        source.commit({{Type::Clear, "", ""}});
        completed(source.dispatch(target, replica));
        MDBXC_TEST_ASSERT(replica.read().rows.empty());
        refuses([&replica]() { replica.commit({{Type::Clear, "", ""}}); });
        w.available = false;
        refuses([&replica]() { replica.read(); });
        MDBXC_TEST_ASSERT(source.dispatch(target, replica).status == Status::Fenced);
        w.available = true;
        completed(source.dispatch(target, replica));
        ++w.appointed.epoch;
        MDBXC_TEST_ASSERT(source.dispatch(target, replica).status == Status::Fenced);
        refuses([&source]() { source.commit({{Type::Put, "later", "no"}}); });
        refuses([&replica]() { replica.read(); });
    }
}
// Preserve an entire outstanding queue while C already holds A[1..3].
// The injected lost batch models a missing cumulative response; a second
// process has a real pre-ACK backup and a different event at position 2.
void disputed_prefix(mdbxc::BackupMode mode, bool same_last, std::size_t limit) {
    const auto s = descriptor();
    const auto c = id(20);
    const auto key = std::string(mode == mdbxc::BackupMode::Compact ? "compact-" : "normal-") +
        (same_last ? "same-" : "different-") + std::to_string(limit);
    Witness a(s), b(s);
    Node source(key + "-A", s, s.origin, a, Open::Create);
    Node target(key + "-C", s, c, a, Open::Create);
    source.commit({{Type::Append, "k", "1"}});
    mdbxc::BackupOptions options;
    options.mode = mode;
    source.backup(key + "-B", options);
    b.history = a.history;
    b.owners = a.owners;
    Node branch(key + "-B", s, s.origin, b, Open::Existing);
    source.commit({{Type::Append, "k", "A2"}});
    source.commit({{Type::Append, "k", "3"}});
    branch.commit({{Type::Append, "k", "B2"}});
    branch.commit({{Type::Append, "k", same_last ? "3" : "B3"}});
    MDBXC_TEST_ASSERT(a.history[0] == b.history[0] && a.history[1] != b.history[1] &&
                      (a.history[2] == b.history[2]) == same_last);
    Link lost([&target, &a](Message packet) -> Bytes {
        if (packet.op != Op::Deliver) return target.exchange(packet.encode());
        MDBXC_TEST_ASSERT(packet.position == 1 && packet.cut == 3);
        for (; packet.position <= 3; ++packet.position) {
            packet.body = a.history.at(packet.position - 1);
            packet.send(target);
        }
        throw vo::Error(Status::Transport, "lost response");
    });
    MDBXC_TEST_ASSERT(source.dispatch(c, lost).status == Status::Transport);
    MDBXC_TEST_ASSERT(target.inspect().through == 3 && !target.inspect().ready);
    source.backup(key + "-before", options);
    MDBXC_TEST_ASSERT(pending(key + "-before", s, c) == a.history);
    Link mixed([&target, &b](Message packet) {
        if (packet.op == Op::Prove) packet.body = b.history.at(packet.position - 1);
        return target.exchange(packet.encode());
    });
    const auto refused = source.dispatch(c, mixed, limit);
    MDBXC_TEST_ASSERT(refused.status == Status::Unverified && refused.proved == 1);
    MDBXC_TEST_ASSERT(branch.dispatch(c, target, limit).status == Status::Unverified);
    branch.commit({{Type::Append, "k", "B4"}});
    MDBXC_TEST_ASSERT(branch.dispatch(c, target, limit).status == Status::Unverified);
    MDBXC_TEST_ASSERT(branch.inspect(c).projected == 0 && target.inspect().through == 3);
    source.backup(key + "-after", options);
    MDBXC_TEST_ASSERT(pending(key + "-after", s, c) == a.history);
    MDBXC_TEST_ASSERT(source.inspect(c).acknowledged == 0);
    const auto verified = source.dispatch(c, target, limit);
    MDBXC_TEST_ASSERT(verified.status == Status::Reopen && verified.proved == 3 &&
                      verified.sent == 0 && source.inspect(c).acknowledged == 3);
    std::cout << "fork " << key << ": 1 equal 2 different 3 "
              << (same_last ? "equal" : "different")
              << ", pending unchanged, B4 refused, reverified ACK3\n";
}

void rollback_and_rebuild(mdbxc::BackupMode mode, std::size_t limit) {
    const auto s = descriptor();
    const auto c = id(22);
    const auto key = std::string(mode == mdbxc::BackupMode::Compact ? "reset-c-" : "reset-n-") +
        std::to_string(limit);
    Witness w(s);
    Node source(key + "-A", s, s.origin, w, Open::Create);
    source.commit({{Type::Append, "k", "1"}});
    {
        Node first(key + "-C", s, c, w, Open::Create);
        MDBXC_TEST_ASSERT(source.dispatch(c, first, limit).status == Status::Reopen);
    }
    {
        Node target(key + "-C", s, c, w, Open::Existing);
        completed(source.dispatch(c, target, limit));
        mdbxc::BackupOptions options;
        options.mode = mode;
        target.backup(key + "-old", options);
        for (const char* value : {"2", "3"}) {
            source.commit({{Type::Append, "k", value}});
            completed(source.dispatch(c, target, limit));
        }
        MDBXC_TEST_ASSERT(target.read().through == 3);
    }
    const auto stale = [&key, &s, &c, &w]() {
        return std::unique_ptr<Node>(new Node(key + "-old", s, c, w, Open::Existing));
    };
    rejects(Status::NewTarget, [&stale]() { stale()->read(); });
    Link restored([&stale](Message packet) { return stale()->exchange(packet.encode()); });
    vo::Worker worker(source, c, restored, 1, 3);
    MDBXC_TEST_ASSERT(source.inspect(c).acknowledged == 3 && source.inspect(c).projected == 3);
    MDBXC_TEST_ASSERT(source.dispatch(c, restored, limit).status == Status::NewTarget);
    MDBXC_TEST_ASSERT(worker.run_once().status == Status::NewTarget && restored.calls == 2);
    source.commit({{Type::Append, "k", "4"}});
    MDBXC_TEST_ASSERT(worker.run_once().status == Status::NewTarget && restored.calls == 3);
    MDBXC_TEST_ASSERT(source.inspect(c).acknowledged == 3 && source.inspect(c).projected == 3);
    const auto next = id(23);
    {
        Node rebuild(key + "-new", s, next, w, Open::Create);
        w.missing = 1;
        MDBXC_TEST_ASSERT(source.dispatch(next, rebuild, limit).status == Status::NewTarget);
        MDBXC_TEST_ASSERT(rebuild.inspect().through == 0 && !rebuild.inspect().ready);
        MDBXC_TEST_ASSERT(source.inspect(next).projected == 0);
        w.missing = 0;
        for (unsigned i = 0; i != 4; ++i) {
            const auto round = source.dispatch(next, rebuild, limit);
            if (round.status == Status::Reopen) break;
            MDBXC_TEST_ASSERT(limit == 1 && round.status == Status::CatchingUp &&
                              round.through == i + 1);
        }
        MDBXC_TEST_ASSERT(rebuild.inspect().through == 4 && !rebuild.inspect().ready);
    }
    Node replacement(key + "-new", s, next, w, Open::Existing);
    completed(source.dispatch(next, replacement, limit));
    MDBXC_TEST_ASSERT(replacement.read().events == source.read().events);
    std::cout << "rollback " << key << ": manual + worker reject empty/next; rebuilt 1..4\n";
}

void existing_geometry_is_a_limit() {
    const auto s = descriptor();
    Witness w(s);
    {
        Node source("size-limit", s, s.origin, w, Open::Create);
        source.commit({{Type::Put, "k", "v"}});
    }
    const auto owners = w.owners;
    vo::Limits smaller;
    smaller.database_bytes /= 2;
    rejects(Status::Configuration, [&s, &w, &smaller]() {
        Node source("size-limit", s, s.origin, w, Open::Existing, smaller);
    });
    MDBXC_TEST_ASSERT(w.owners == owners);
    // A smaller limit must not have been written back during the failed open.
    rejects(Status::Configuration, [&s, &w, &smaller]() {
        Node source("size-limit", s, s.origin, w, Open::Existing, smaller);
    });
    Node source("size-limit", s, s.origin, w, Open::Existing);
    MDBXC_TEST_ASSERT(source.read(1).rows.at("k") == "v");
}

void mismatched_evidence_on_reopen() {
    const auto s = descriptor();
    Witness w(s), other(s);
    const auto c = id(52);
    {
        Node source("evidence-source", s, s.origin, w, Open::Create);
        Node replica("evidence-replica", s, c, w, Open::Create);
        source.commit({{Type::Put, "k", "A"}});
        MDBXC_TEST_ASSERT(source.dispatch(c, replica).status == Status::Reopen);
        Node branch("evidence-other", s, s.origin, other, Open::Create);
        branch.commit({{Type::Put, "k", "B"}});
    }
    // Same sequence and scope, different bytes. Neither role may take over.
    const auto active = w.owners;
    other.owners = active;
    rejects(Status::Unverified, [&s, &other]() {
        Node source("evidence-source", s, s.origin, other, Open::Existing);
    });
    rejects(Status::Unverified, [&s, &other, &c]() {
        Node replica("evidence-replica", s, c, other, Open::Existing);
    });
    MDBXC_TEST_ASSERT(other.owners == active);
    Node source("evidence-source", s, s.origin, w, Open::Existing);
    Node replica("evidence-replica", s, c, w, Open::Existing);
    completed(source.dispatch(c, replica));
    MDBXC_TEST_ASSERT(replica.read(1).rows.at("k") == "A");
}

void untrusted_frames_and_commit_fence() {
    const auto s = descriptor();
    Witness w(s);
    const auto c = id(21);
    Node source("frames-origin", s, s.origin, w, Open::Create);
    Node target("frames-receiver", s, c, w, Open::Create);
    source.commit({{Type::Put, "a", "1"}});
    Link down([](Message) -> Bytes { throw vo::Error(Status::Transport, "offline"); });
    vo::Worker retry(source, c, down, 2, 2);
    MDBXC_TEST_ASSERT(retry.run_once().status == Status::Transport && down.calls == 3);
    Link old([](Message) { return Bytes{'M', 'D', 'B', 'X'}; });
    vo::Worker unsupported(source, c, old);
    MDBXC_TEST_ASSERT(unsupported.run_once().status == Status::Unsupported && old.calls == 1);
    MDBXC_TEST_ASSERT(source.inspect(c).projected == 0);
    for (unsigned variant = 0; variant < 7; ++variant) {
        Link altered([&target, variant](Message packet) {
            if (packet.op != Op::Deliver) return target.exchange(packet.encode());
            auto ack = packet;
            ack.reply = true;
            ack.body.clear();
            ack.through = packet.position;
            if (variant == 1) ++ack.through;
            if (variant == 2) ack.attempt = id(244);
            if (variant == 3) ++ack.scope.epoch;
            if (variant == 4) ack.op = Op::Admit;
            auto bytes = ack.encode();
            if (variant == 5) bytes.push_back(0);
            if (variant == 6) bytes[Message::overhead() - 1] = 0x7f;
            return bytes;
        });
        MDBXC_TEST_ASSERT(source.dispatch(c, altered).status == Status::Unverified);
        const auto queue = source.inspect(c);
        MDBXC_TEST_ASSERT(queue.acknowledged == 0 && queue.projected == 1);
        MDBXC_TEST_ASSERT(target.inspect().through == 0);
    }
    Link expire([&target, &w](Message packet) {
        auto result = target.exchange(packet.encode());
        if (packet.op == Op::Deliver) ++w.appointed.epoch;
        return result;
    });
    MDBXC_TEST_ASSERT(source.dispatch(c, expire).status == Status::Fenced);
    rejects(Status::Fenced, [&target]() { target.read(); });
    // The test supervisor restores the original term only to inspect durable
    // state, not as a supported failover mechanism.
    w.appointed = s;
    MDBXC_TEST_ASSERT(source.inspect(c).acknowledged == 0 && target.inspect().through == 1);
    MDBXC_TEST_ASSERT(source.dispatch(c, target).status == Status::Reopen);
    MDBXC_TEST_ASSERT(source.inspect(c).acknowledged == 1);
    std::cout << "MXVO forged replies, malformed lengths, stale term and retry bounds passed\n";
}

void replacement_during_exchange() {
    const auto s = descriptor();
    Witness w(s);
    const auto c = id(22);
    Node source("replacement-origin", s, s.origin, w, Open::Create);
    source.commit({{Type::Put, "x", "y"}});
    auto path = "replacement-target";
    std::unique_ptr<Node> target(new Node(path, s, c, w, Open::Create));
    Link changed([&target, &w, &s, &c, path](Message packet) {
        auto result = target->exchange(packet.encode());
        if (packet.op == Op::Hello || packet.op == Op::Deliver) {
            target.reset();
            target.reset(new Node(path, s, c, w, Open::Existing));
        }
        return result;
    });
    MDBXC_TEST_ASSERT(source.dispatch(c, changed).status != Status::Complete);
    MDBXC_TEST_ASSERT(source.inspect(c).projected == 0 && target->inspect().through == 0);
    Link switched([&target, &w, &s, &c, path](Message packet) {
        auto result = target->exchange(packet.encode());
        if (packet.op == Op::Deliver) {
            target.reset();
            target.reset(new Node(path, s, c, w, Open::Existing));
        }
        return result;
    });
    MDBXC_TEST_ASSERT(source.dispatch(c, switched).status == Status::Fenced);
    MDBXC_TEST_ASSERT(source.inspect(c).acknowledged == 0 && target->inspect().through == 1);
    auto repaired = source.dispatch(c, *target);
    completed(repaired);
    MDBXC_TEST_ASSERT(repaired.sent == 0 && repaired.proved == 1);
    MDBXC_TEST_ASSERT(target->read(1).rows.at("x") == "y");
}

void independent_partition_correction() {
    const auto p = descriptor(1);
    auto q = descriptor(2);
    q.origin = id(19);
    Witness pw(p), qw(q);
    const auto c = id(20);
    const auto key = "EURUSD:2026-01-02T00:00Z";
    Node a("quotes-p", p, p.origin, pw, Open::Create);
    Node b("quotes-q", q, q.origin, qw, Open::Create);
    a.commit({{Type::Put, key, "P:100.0"}, {Type::Append, "audit", "P1"}});
    b.commit({{Type::Put, key, "Q:100.1"}, {Type::Append, "audit", "Q1"}});
    {
        Node first("read-p", p, c, pw, Open::Create);
        Node second("read-q", q, c, qw, Open::Create);
        MDBXC_TEST_ASSERT(a.dispatch(c, first).status == Status::Reopen);
        MDBXC_TEST_ASSERT(b.dispatch(c, second).status == Status::Reopen);
    }
    Node first("read-p", p, c, pw, Open::Existing);
    Node second("read-q", q, c, qw, Open::Existing);
    completed(a.dispatch(c, first));
    completed(b.dispatch(c, second));
    MDBXC_TEST_ASSERT(a.dispatch(c, second).status == Status::Configuration);
    MDBXC_TEST_ASSERT(first.read(1).rows.at(key) == "P:100.0");
    MDBXC_TEST_ASSERT(second.read(1).rows.at(key) == "Q:100.1");
    a.commit({{Type::Put, key, "P:99.9"}, {Type::Append, "audit", "P2"}});
    pw.missing = 2;
    vo::Worker pa(a, c, first);
    MDBXC_TEST_ASSERT(pa.run_once().status == Status::NewTarget);
    MDBXC_TEST_ASSERT(first.inspect().through == 1 && a.inspect(c).acknowledged == 1);
    rejects(Status::Revalidate, [&first]() { first.read(2); });
    b.commit({{Type::Put, key, "Q:100.2"}, {Type::Append, "audit", "Q2"}});
    completed(b.dispatch(c, second));
    MDBXC_TEST_ASSERT(second.read(2).rows.at(key) == "Q:100.2");
    b.commit({{Type::Remove, key, ""}, {Type::Append, "audit", "Q3"}});
    completed(b.dispatch(c, second));
    const auto cleared = second.read(3);
    MDBXC_TEST_ASSERT(cleared.rows.empty() && cleared.events.size() == 3);
    MDBXC_TEST_ASSERT(first.inspect().through == 1);
    pw.missing = 0;
    completed(pa.run_once());
    const auto corrected = first.read(2);
    MDBXC_TEST_ASSERT(corrected.rows.at(key) == "P:99.9" && corrected.events.size() == 2);
    a.commit({{Type::Clear, "", ""}, {Type::Append, "audit", "P3"}});
    completed(pa.run_once());
    MDBXC_TEST_ASSERT(first.read().rows.empty() && second.read(3).events == cleared.events);
    std::cout << "independent P/Q correction, metadata, gap, deletion, clear and catch-up passed\n";
}

void catchup_and_deadlines() {
    const auto scope = descriptor();
    const auto c = id(20);
    Witness w(scope);
    Node a("stream-origin", scope, scope.origin, w, Open::Create);
    a.commit({{Type::Put, "a", "1"}});
    {
        Node target("stream-copy", scope, c, w, Open::Create);
        Link advance([&target, &a, &c](Message packet) {
            // Complete a new local commit during RPC. No source MDBX txn,
            // writer lock or scope lease may survive the call to exchange.
            if (packet.op == Op::Deliver) {
                MDBXC_TEST_ASSERT(a.dispatch(c, target).status == Status::Busy);
                a.commit({{Type::Put, "b", "2"}});
            }
            return target.exchange(packet.encode());
        });
        MDBXC_TEST_ASSERT(a.dispatch(c, advance).status == Status::CatchingUp);
        MDBXC_TEST_ASSERT(!target.inspect().ready && target.inspect().through == 1);
        MDBXC_TEST_ASSERT(a.dispatch(c, target).status == Status::Reopen);
    }
    vo::Limits policy;
    policy.ttl = std::chrono::milliseconds(500);
    policy.freshness = std::chrono::milliseconds(250);
    policy.max_lag = 1;
    Node target("stream-copy", scope, c, w, Open::Existing, policy);
    completed(a.dispatch(c, target));
    const auto data = target.read(2);
    MDBXC_TEST_ASSERT(data.rows.at("a") == "1" && data.rows.at("b") == "2");
    std::this_thread::sleep_for(policy.freshness);
    rejects(Status::Revalidate, [&target]() { target.read(); });
    completed(a.dispatch(c, target));
    Link expire([&target, &policy](Message packet) {
        if (packet.op == Op::Admit) std::this_thread::sleep_for(policy.ttl);
        return target.exchange(packet.encode());
    });
    MDBXC_TEST_ASSERT(a.dispatch(c, expire).status == Status::Revalidate);
    completed(a.dispatch(c, target));
    MDBXC_TEST_ASSERT(target.read(2).rows == a.read().rows);
}

void continuous_tail(std::uint64_t allowed) {
    const auto s = descriptor();
    const auto c = id(57);
    Witness w(s);
    vo::Limits policy;
    policy.max_lag = allowed;
    const auto prefix = "moving-" + std::to_string(allowed);
    Node source(prefix + "-source", s, s.origin, w, Open::Create, policy);
    source.commit({{Type::Put, "key", "0"}});
    {
        Node staged(prefix + "-target", s, c, w, Open::Create, policy);
        MDBXC_TEST_ASSERT(source.dispatch(c, staged).status == Status::Reopen);
    }
    Node target(prefix + "-target", s, c, w, Open::Existing, policy);
    completed(source.dispatch(c, target));
    source.commit({{Type::Put, "key", "1"}});
    unsigned incoming = 1;
    Link traffic([&source, &target, &incoming](Message request) {
        // Alternate both sides of the Finish request boundary.
        if (request.op == Op::Finish && request.position % 2 != 0)
            source.commit({{Type::Put, "key", std::to_string(++incoming)}});
        auto bytes = target.exchange(request.encode());
        if (request.op == Op::Deliver && request.position % 2 == 0)
            source.commit({{Type::Put, "key", std::to_string(++incoming)}});
        return bytes;
    });
    vo::Worker poll(source, c, traffic, 2, 0);
    const unsigned rounds = 64;
    for (unsigned i = 1; i <= rounds; ++i) {
        const auto result = poll.run_once();
        MDBXC_TEST_ASSERT(result.status == Status::CatchingUp && result.through == i + 1 &&
                          result.sent == 1 && result.proved == 0 && incoming == i + 1);
        MDBXC_TEST_ASSERT(source.inspect(c).acknowledged == i + 1 && w.history.size() == i + 2);
        MDBXC_TEST_ASSERT(target.inspect().ready == (allowed != 0));
        MDBXC_TEST_ASSERT(w.floors.at(c) == (allowed ? i + 1 : 1));
        if (allowed)
            MDBXC_TEST_ASSERT(target.read(i + 1).rows.at("key") == std::to_string(i));
        else
            rejects(Status::Revalidate, [&target]() { target.read(); });
        rejects(Status::Revalidate, [&target, i]() { target.read(i + 2); });
    }
    MDBXC_TEST_ASSERT(traffic.calls == 4 * rounds);
    source.commit({{Type::Remove, "key", ""}});
    MDBXC_TEST_ASSERT(!target.inspect().ready);
    const auto final = source.dispatch(c, target);
    completed(final);
    MDBXC_TEST_ASSERT(final.sent == 2 && final.proved == 0 && target.read().rows.empty());
    std::cout << "MXVO max_lag=" << allowed << " moving deliveries=" << rounds
              << " proofs=0 RPCs=" << traffic.calls << " lag=1; overload and delete verified\n";
}

void doubtful_finish_requires_cold_proof() {
    const auto s = descriptor();
    const auto c = id(58);
    Witness w(s);
    Node source("doubt-source", s, s.origin, w, Open::Create);
    source.commit({{Type::Put, "k", "0"}});
    {
        Node staged("doubt-target", s, c, w, Open::Create);
        MDBXC_TEST_ASSERT(source.dispatch(c, staged).status == Status::Reopen);
    }
    Node target("doubt-target", s, c, w, Open::Existing);
    completed(source.dispatch(c, target));
    for (unsigned fault = 0; fault < 6; ++fault) {
        Link link([&source, &target, &w, c, fault](Message request) -> Bytes {
            if (request.op != Op::Finish) return target.exchange(request.encode());
            if (fault == 0) {
                // There is no new commit. A matching echo alone proves nothing.
                request.reply = true;
                request.status = Status::CatchingUp;
                request.through = request.position;
                return request.encode();
            }
            source.commit({{Type::Put, "k", std::to_string(fault)}});
            auto reply = Message::decode(target.exchange(request.encode()), request.limit);
            MDBXC_TEST_ASSERT(reply.status == Status::CatchingUp);
            if (fault == 1) reply.attempt = id(210);
            if (fault == 2) ++reply.through;
            if (fault == 3) w.receipts.erase(c);
            if (fault == 4) throw vo::Error(Status::CatchingUp, "not a verified reply");
            if (fault == 5) throw std::runtime_error("lost response");
            return reply.encode();
        });
        const auto result = source.dispatch(c, link);
        MDBXC_TEST_ASSERT(result.status == (fault == 5 ? Status::Transport :
                                           fault == 4 ? Status::CatchingUp : Status::Unverified));
        if (fault) MDBXC_TEST_ASSERT(!target.inspect().ready);
        const auto before = target.inspect().through;
        const auto retry = source.dispatch(c, target);
        completed(retry);
        MDBXC_TEST_ASSERT(retry.proved == before && target.read().rows == source.read().rows);
    }
}

void revocation_during_commit() {
    auto s = descriptor();
    Witness w(s);
    std::mutex guard;
    std::condition_variable signal;
    bool paused = false, proceed = false;
    vo::Hook hook = [&guard, &signal, &paused, &proceed](vo::Boundary boundary) {
        if (boundary != vo::Boundary::BeforeLocal) return;
        std::unique_lock<std::mutex> lock(guard);
        paused = true;
        signal.notify_all();
        signal.wait(lock, [&proceed]() { return proceed; });
    };
    Node source("fence-source", s, s.origin, w, Open::Create, vo::Limits(), hook);
    std::thread writer([&source]() { source.commit({{Type::Put, "k", "1"}}); });
    {
        std::unique_lock<std::mutex> lock(guard);
        signal.wait(lock, [&paused]() { return paused; });
        MDBXC_TEST_ASSERT(!w.lock.try_lock());
        proceed = true;
    }
    signal.notify_all();
    {
        std::lock_guard<std::mutex> lock(w.lock);
        MDBXC_TEST_ASSERT(w.history.size() == 1);
        ++w.appointed.epoch;
    }
    writer.join();
    rejects(Status::Fenced, [&source]() { source.commit({{Type::Put, "k", "2"}}); });
    MDBXC_TEST_ASSERT(w.history.size() == 1);
    std::cout << "scope lease held through local commit; revoked writer refused\n";
}

} // namespace

int main() {
    admission_and_resume();
    existing_geometry_is_a_limit();
    mismatched_evidence_on_reopen();
    untrusted_frames_and_commit_fence();
    replacement_during_exchange();
    independent_partition_correction();
    catchup_and_deadlines();
    continuous_tail(0);
    continuous_tail(1);
    doubtful_finish_requires_cold_proof();
    revocation_during_commit();
    for (auto mode : {mdbxc::BackupMode::Normal, mdbxc::BackupMode::Compact}) {
        for (auto limit : {0u, 1u}) {
            disputed_prefix(mode, false, limit);
            disputed_prefix(mode, true, limit);
            rollback_and_rebuild(mode, limit);
        }
    }
    std::cout << "MXVO admission and durable resume passed\n";
}
