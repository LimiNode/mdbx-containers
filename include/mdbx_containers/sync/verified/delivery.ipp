        // Only one transfer per route. An unknown recipient reserves a slot
        // temporarily: do not charge a failed handshake to the route limit.
        std::shared_ptr<Route> select(const NodeId& receiver) {
            std::lock_guard<std::mutex> lock(m_directory);
            auto it = m_routes.find(receiver);
            if (it == m_routes.end()) {
                require(m_routes.size() < m_limits.max_receivers, Status::Limit,
                        "receiver limit reached");
                it = m_routes.emplace(receiver, std::make_shared<Route>()).first;
            }
            require(!it->second->active, Status::Busy, "route already transferring");
            it->second->active = true;
            return it->second;
        }

        void release(const NodeId& receiver, Route& route) {
            std::lock_guard<std::mutex> lock(m_directory);
            route.active = false;
            if (!route.retained) m_routes.erase(receiver);
        }

        // Slots are in-flight RPC budgets, not pinned MDBX readers. No
        // sleeping on a TTL or building one snapshot in RAM per receiver.
        struct Transfer {
            Node& node;
            explicit Transfer(Node& endpoint) : node(endpoint) {
                std::lock_guard<std::mutex> lock(node.m_directory);
                require(node.m_transfers < node.m_limits.max_transfers, Status::Busy,
                        "MXVO no transfer slot");
                ++node.m_transfers;
            }
            ~Transfer() {
                std::lock_guard<std::mutex> lock(node.m_directory);
                --node.m_transfers;
            }
        };

        // One projection transaction, no network in scope. This profile
        // **never** seeds a new route at N>1 or skips a missing journal row.
        std::uint64_t project(const Message& packet, std::uint64_t through,
                              std::uint64_t end, bool cold, Route& route) {
            const auto term = fence();
            check_peer(packet, *term);
            require(term->matches(packet.receiver, packet.attempt, through, false),
                    Status::Unverified, "missing proof of admission");
            route.retained = true;
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            auto raw = txn.handle();
            check_tail(raw, *term);
            auto* env = m_conn->env_handle();
            LogicalOutboxStore box(env);
            const auto& id = packet.receiver;
            const auto& db = m_scope.db;
            auto projected = box.known_tail(raw, db, id);
            const auto acknowledged = box.acknowledged_through(raw, db, id);
            require(acknowledged <= through && through >= term->floor(id),
                    Status::NewTarget, "receiver behind a proven prefix");
            require(projected <= packet.cut &&
                    (!projected || box.route_origin(raw, db, id) == m_scope.origin),
                    Status::Unverified, "projection outside current history");
            if (cold) {
                auto at = acknowledged;
                box.for_each_pending(raw, db, id, [this, &term, &at](const LogicalDeliveryEnvelope& e) {
                    require(e.origin_sequence == ++at &&
                            term->read(at) == LogicalDeliveryEnvelopeCodec::encode(e, &m_bounds),
                            Status::Unverified, "outbox differs from retained authority");
                }, &m_bounds);
                require(at == projected, Status::Unverified, "pending projection has gaps");
            }
            if (end > projected) {
                LogicalJournalStore journal(env);
                journal.for_each_after(raw, db, m_scope.origin, projected,
                    [this, &box, &term, raw, &id, &projected](const LogicalDeliveryEnvelope& e) {
                        require(e.origin_sequence == projected + 1 &&
                                term->read(e.origin_sequence) ==
                                    LogicalDeliveryEnvelopeCodec::encode(e, &m_bounds),
                                Status::Unverified, "cannot project unverifiable history");
                        box.project(raw, id, e, &m_bounds);
                        ++projected;
                    }, &m_bounds, static_cast<std::size_t>(end - projected));
                require(projected == end, Status::Unverified, "incomplete retained journal");
                txn.commit();
            }
            return acknowledged;
        }

        void check_peer(const Message& packet, const Lease& term) const {
            require(term.owner(packet.receiver) == packet.target_session &&
                    term.tail() >= packet.cut, Status::Fenced, "peer or writer replaced");
        }

        Bytes page(const Message& packet, const Route& route) const {
            require(Clock::now() - route.started < m_limits.ttl,
                    Status::Revalidate, "MXVO attempt expired");
            auto term = fence();
            check_peer(packet, *term);
            const auto bytes = term->read(packet.position);
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            check_tail(txn.handle(), *term);
            const auto envelope = LogicalDeliveryEnvelopeCodec::decode(bytes, &m_bounds);
            require(envelope.origin_sequence == packet.position &&
                    envelope.origin_node_id == m_scope.origin &&
                    envelope.destination_db_uuid == m_scope.db, Status::Unverified,
                    "missing evidence for requested position");
            LogicalJournalStore(m_conn->env_handle()).verify_envelope(txn.handle(), envelope, &m_bounds);
            return bytes;
        }

        void clean(const Message& packet, const Route& route, std::uint64_t acknowledged) {
            auto term = fence();
            check_peer(packet, *term);
            require(term->matches(packet.receiver, packet.attempt, packet.position, false),
                    Status::Unverified, "missing durable receipt");
            require(Clock::now() - route.started < m_limits.ttl,
                    Status::Revalidate, "MXVO response expired");
            observe(Boundary::AckReceived);
            auto txn = m_conn->transaction(TransactionMode::WRITABLE);
            check_tail(txn.handle(), *term);
            LogicalOutboxStore box(m_conn->env_handle());
            const auto& db = m_scope.db;
            const auto& id = packet.receiver;
            auto raw = txn.handle();
            const auto through = packet.position;
            require(through > acknowledged && through <= packet.cut &&
                    box.acknowledged_through(raw, db, id) == acknowledged &&
                    through <= box.known_tail(raw, db, id) &&
                    box.route_origin(raw, db, id) == m_scope.origin,
                    Status::Unverified, "outbox moved before ACK");
            auto cursor = acknowledged;
            const auto count = static_cast<std::size_t>(through - acknowledged);
            box.for_each_pending(raw, db, id, [this, &term, &cursor](const LogicalDeliveryEnvelope& e) {
                require(e.origin_sequence == ++cursor &&
                        LogicalDeliveryEnvelopeCodec::encode(e, &m_bounds) == term->read(cursor),
                        Status::Unverified, "sparse or changed outbox");
            }, &m_bounds, count);
            require(cursor == through && box.acknowledge_through(raw, db, id, through) == count,
                    Status::Unverified, "ACK cannot clean complete proven prefix");
            check_owner(*term);
            txn.commit();
            observe(Boundary::Cleaned);
        }

        void transfer(const NodeId& receiver, Route& route, Peer& peer,
                      std::size_t limit, Round& result) {
            Transfer slot(*this);
            Message packet;
            packet.scope = m_scope;
            packet.receiver = receiver;
            packet.source_session = m_session;
            packet.attempt = nonce();
            packet.limit = m_limits.message_bytes;
            const bool warm = route.verified && Clock::now() - route.started < m_limits.ttl;
            route.started = Clock::now();
            {
                auto term = fence();
                auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
                check_tail(txn.handle(), *term);
                packet.cut = m_through;
                if (warm && term->owner(receiver) == route.session)
                    packet.target_session = route.session;
            }
            const auto hello = packet.send(peer);
            const auto start = hello.through;
            const bool cold = is_zero_sync_id(packet.target_session);
            packet.target_session = hello.target_session;
            if (cold) {
                packet.op = Op::Prove;
                for (std::uint64_t seq = 1; seq <= start; ++seq) {
                    packet.position = seq;
                    packet.body = page(packet, route);
                    packet.send(peer);
                    ++result.proved;
                }
            } else {
                require(route.through == start, Status::Revalidate, "receiver moved between rounds");
            }
            packet.body.clear();
            packet.position = start;
            packet.op = Op::Admit;
            packet.send(peer);
            require(Clock::now() - route.started < m_limits.ttl,
                    Status::Revalidate, "MXVO admission expired");
            const auto end = limit && limit < packet.cut - start ? start + limit : packet.cut;
            auto acknowledged = project(packet, start, end, cold, route);
            result.through = start;
            if (acknowledged < start) clean(packet, route, acknowledged);
            packet.op = Op::Deliver;
            for (std::uint64_t seq = start + 1; seq <= end; ++seq) {
                packet.position = seq;
                packet.body = page(packet, route);
                packet.send(peer);
                clean(packet, route, seq - 1);
                ++result.sent;
                result.through = seq;
            }
            result.status = Status::CatchingUp;
            if (end == packet.cut) {
                packet.op = Op::Finish;
                packet.body.clear();
                const auto reply = packet.checked_reply(peer, true);
                const auto term = fence();
                check_peer(packet, *term);
                require(Clock::now() - route.started < m_limits.ttl,
                        Status::Revalidate, "MXVO publication expired");
                const bool published = reply.status == Status::Complete;
                require(term->matches(receiver, packet.attempt, end, published),
                        Status::Unverified, "missing receiver receipt");
                if (published) {
                    require(term->floor(receiver) == end, Status::Unverified, "missing publication floor");
                    if (term->tail() == end) result.status = Status::Complete;
                } else {
                    // A growing tail changes freshness, not the proof. A
                    // transport error, forged echo, stale lease or uncommitted
                    // witness intent must still invalidate the route.
                    require(term->tail() > end && term->floor(receiver) <= end,
                            Status::Unverified, "inconsistent catch-up receipt");
                    auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
                    check_tail(txn.handle(), *term);
                }
            }
            route.verified = true;
            route.through = end;
            route.session = packet.target_session;
        }

        static void fail(Message& ack, Status status, const std::string& reason) {
            ack.status = status;
            ack.through = 0;
            const auto cap = (std::min)(std::size_t(256), reason.size());
            ack.body.assign(reason.begin(), reason.begin() + cap);
        }

        void receive(const Message& packet, Lease& term, Message& ack) {
            require(term.owner(m_scope.origin) == packet.source_session &&
                    packet.cut <= term.tail() && packet.cut >= m_through &&
                    m_through >= term.floor(m_local),
                    Status::Unverified, "foreign or stale writer/receiver");
            if (packet.op == Op::Hello) {
                require(packet.position == 0, Status::Unverified, "bad hello");
                const bool resume = !is_zero_sync_id(packet.target_session);
                if (resume) {
                    require(m_admitted && packet.target_session == m_session &&
                            m_source == packet.source_session, Status::Revalidate, "new session required");
                } else {
                    m_ready = false;
                }
                m_admitted = false;
                m_attempt = packet.attempt;
                m_source = packet.source_session;
                m_started = Clock::now();
                m_cut = packet.cut;
                m_proved = resume ? m_through : 0;
                ack.through = m_through;
                return;
            }
            require(m_source == packet.source_session && packet.target_session == m_session &&
                    packet.attempt == m_attempt && packet.cut == m_cut &&
                    Clock::now() - m_started < m_limits.ttl,
                    Status::Revalidate, "stale or foreign attempt");
            ack.through = packet.position;
            if (packet.op == Op::Prove) {
                require(!m_admitted && m_proved + 1 == packet.position &&
                        packet.position <= m_through && packet.body == term.read(packet.position),
                        Status::Unverified, "inconsistent prefix proof");
                const auto e = LogicalDeliveryEnvelopeCodec::decode(packet.body, &m_bounds);
                auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
                LogicalDeliveryStore replay(m_conn->env_handle());
                require(e.origin_sequence == packet.position &&
                        replay.contains(txn.handle(), e, &m_bounds), Status::Unverified,
                        "missing or conflicting replay evidence");
                ++m_proved;
            } else if (packet.op == Op::Admit) {
                require(packet.position == m_through && m_through == m_proved,
                        Status::Unverified, "prefix not proven");
                term.acknowledge(m_local, packet.attempt, m_through, false);
                m_admitted = true;
            } else {
                require(m_admitted, Status::Revalidate, "no verified prefix");
                if (packet.op == Op::Finish) {
                    require(packet.position == m_cut && packet.position == m_through,
                            Status::Unverified, "incomplete stream");
                    // The initial check proved tail >= cut under this lease.
                    // Echo only verified progress; never advance the publication
                    // floor when the local freshness policy forbids a read.
                    if (term.tail() - m_cut > m_limits.max_lag) {
                        m_ready = false;
                        ack.status = Status::CatchingUp;
                        return;
                    }
                    require(m_finished || term.floor(m_local) != 0 ||
                            (m_reopened && m_at_open == m_through),
                            Status::Reopen, "reopen staged target before first publication");
                    term.confirm(m_local, m_through);
                    require(term.floor(m_local) == m_through,
                            Status::Unverified, "publication checkpoint missing");
                    term.acknowledge(m_local, packet.attempt, m_through, true);
                    m_finished = true;
                    m_ready = true;
                    m_confirmed = Clock::now();
                } else {
                    require(packet.position == m_through + 1 && packet.position <= m_cut &&
                            packet.body == term.read(packet.position),
                            Status::Unverified, "unproven or noncontiguous delivery");
                    const auto e = LogicalDeliveryEnvelopeCodec::decode(packet.body, &m_bounds);
                    budget(e, packet.body);
                    m_ready = false;
                    observe(Boundary::BeforeApply);
                    const auto applied = m_engine->apply_ordered_logical_delivery_envelope(
                        e, nullptr, &m_bounds, &m_local);
                    require(applied.ok && applied.acknowledged_through == packet.position,
                            Status::Unverified, applied.error.c_str());
                    account(e, packet.body);
                    m_proved = m_through;
                    observe(Boundary::Applied);
                    term.acknowledge(m_local, packet.attempt, m_through, false);
                }
            }
        }
