void configure(const std::string& path, Open open) {
            if (open == Open::Create) {
                // Exclusive MDBX mode excludes concurrent opens but does not
                // distinguish a new target from an existing empty database.
                // Reserve the path first. A failed provision leaves a staging
                // file for inspection; never delete or reuse it implicitly.
                create_directories(path);
#ifdef _WIN32
                HANDLE file = CreateFileW(utf8_to_wide(path).c_str(), GENERIC_WRITE, 0,
                                          nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                require(file != INVALID_HANDLE_VALUE, Status::NewTarget,
                        "MXVO requires a writable, unused file path");
                CloseHandle(file);
#else
                const int file = ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
                require(file >= 0, Status::NewTarget, "MXVO requires a writable, unused file path");
                ::close(file);
#endif
            }
            Config cfg;
            cfg.pathname = path;
            cfg.max_dbs = 16;
            cfg.page_size = 4096;
            cfg.size_upper = m_limits.database_bytes;
            cfg.relative_to_exe = false;
            m_conn->configure(cfg);
            auto lock = m_conn->lifecycle_lock();
            m_conn->initialize(lock, nullptr, open == Open::Create
                ? Connection::OpenPolicy::Exclusive : Connection::OpenPolicy::ExistingExclusive);
            m_generation = m_conn->environment_generation();
        }

        static std::uint64_t entries(MDBX_txn* txn, const char* name,
                                     MDBX_db_flags_t flags = MDBX_DB_DEFAULTS) {
            MDBX_dbi dbi;
            check_mdbx(mdbx_dbi_open(txn, name, flags, &dbi), "MXVO open inventory");
            unsigned actual = 0;
            check_mdbx(mdbx_dbi_flags(txn, dbi, &actual), "MXVO inventory flags");
            require(actual == static_cast<unsigned>(flags),
                    Status::Unverified, "MXVO incompatible DBI flags");
            MDBX_stat stat;
            check_mdbx(mdbx_dbi_stat(txn, dbi, &stat, sizeof(stat)), "MXVO count inventory");
            return stat.ms_entries;
        }

        std::string schema(const char* role) const {
            return std::string("mxvo.1.") + role + ".bytes." +
                hex_id(m_scope.partition) + "." + hex_id(m_scope.incarnation) +
                "." + std::to_string(m_scope.epoch);
        }

        LogicalSchemaRecord record(const ILogicalTableAdapter& adapter) const {
            LogicalSchemaRecord result;
            const auto ref = adapter.schema_ref();
            result.dbi_name = adapter.primary_dbi();
            result.dbi_names = adapter.affected_dbis();
            result.schema_version = ref.schema_version;
            result.kind = ref.kind;
            if (adapter.requires_ordered_delivery())
                result.ordered_delivery_origin_node_id = m_scope.origin;
            return result;
        }

        void verify_schema(MDBX_txn* txn, const ILogicalTableAdapter& adapter) const {
            SchemaRegistryStore registry(m_conn->env_handle());
            const auto expected = record(adapter);
            LogicalSchemaRecord found;
            require(registry.get(txn, adapter.schema_ref().schema_id, found) &&
                    found.kind == expected.kind && found.flags == expected.flags &&
                    found.schema_version == expected.schema_version &&
                    found.dbi_name == expected.dbi_name && found.dbi_names == expected.dbi_names &&
                    found.ordered_delivery_origin_node_id == expected.ordered_delivery_origin_node_id,
                    Status::Unverified, "MXVO map incarnation, schema or origin changed");
        }

        void initialize(Open open, Lease& term) {
            const bool fresh = open == Open::Create;
            {
                auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
                const auto info = m_conn->inspect_environment(txn);
                // Identify a foreign inventory before applying MXVO-specific limits.
                const auto inventory = entries(txn.handle(), nullptr);
                if (!fresh) {
                    // Seven SyncEngine stores + two user maps. The writer also
                    // owns one receiver-neutral journal, including at tail 0.
                    require(inventory == (writer() ? 10u : 9u), Status::NewTarget,
                            "MXVO unknown or partial environment; use a new target");
                }
                require(info.page_size == 4096u && !info.relaxed_sync && !info.write_map &&
                        info.upper <= static_cast<std::uint64_t>(m_limits.database_bytes) &&
                        info.max_dupsort_value_bytes >= 8u, Status::Configuration,
                        "MXVO requires bounded durable 4 KiB geometry");
                m_key_limit = info.max_key_bytes;
                m_event_limit = info.max_dupsort_value_bytes - 8u;
                if (fresh) {
                    require(inventory == 0,
                            Status::NewTarget, "MXVO creation requires a fresh dedicated target");
                } else {
                    require(entries(txn.handle(), "_mdbxc_applied") == 0 &&
                            entries(txn.handle(), "_mdbxc_changelog") == 0 &&
                            entries(txn.handle(), "_mdbxc_sync_schema") == 2 &&
                            entries(txn.handle(), "_mdbxc_meta") == 3,
                            Status::Unverified, "MXVO unexpected raw or schema state");
                    // The legacy engine can create missing stores. Confirm
                    // every name and flags before invoking its constructor.
                    entries(txn.handle(), "rows");
                    entries(txn.handle(), "events", MDBX_DUPSORT);
                    entries(txn.handle(), "_mdbxc_logical_delivery");
                    entries(txn.handle(), "_mdbxc_logical_delivery_order");
                    entries(txn.handle(), "_mdbxc_logical_outbox");
                    if (writer()) entries(txn.handle(), "_mdbxc_logical_journal");
                }
            }
            m_engine.reset(new SyncEngine(m_conn));
            if (fresh) m_engine->initialize_local_identity(m_local, m_scope.db);
            const auto flags = fresh ? MDBX_CREATE : MDBX_DB_DEFAULTS;
            m_rows.reset(new Map(m_conn, "rows", flags));
            m_events.reset(new Events(m_conn, "events", flags));
            m_map_adapter.reset(new MapAdapter(*m_rows, schema("rows")));
            m_event_adapter.reset(new EventAdapter(*m_events, schema("events")));
            if (fresh) {
                auto txn = m_conn->transaction(TransactionMode::WRITABLE);
                SchemaRegistryStore registry(m_conn->env_handle());
                registry.register_or_verify(txn.handle(), schema("rows"), record(*m_map_adapter));
                registry.register_or_verify(txn.handle(), schema("events"), record(*m_event_adapter));
                if (writer()) LogicalJournalStore(m_conn->env_handle()).initialize(txn.handle());
                txn.commit();
            }
            m_engine->register_logical_adapter(*m_map_adapter);
            m_engine->register_logical_adapter(*m_event_adapter);
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            const auto raw = txn.handle();
            MetaStore meta(m_conn->env_handle());
            meta.open(raw);
            require(meta.get_node_id(raw) == m_local && meta.get_db_uuid(raw) == m_scope.db &&
                    meta.get_schema_version(raw) == meta_schema_version() && meta.get_local_seq(raw) == 0,
                    Status::Configuration, "MXVO identity mismatch");
            verify_schema(raw, *m_map_adapter);
            verify_schema(raw, *m_event_adapter);
            audit(raw, term, fresh);
            m_reopened = !fresh;
            m_at_open = m_through;
        }

        std::uint64_t position(MDBX_txn* txn) const {
            if (writer())
                return LogicalJournalStore(m_conn->env_handle()).known_tail(
                    txn, m_scope.db, m_scope.origin);
            return LogicalDeliveryOrderStore(m_conn->env_handle()).last_applied(txn, m_scope.origin);
        }

        void check_tail(MDBX_txn* txn, Lease& term) const {
            require(position(txn) == m_through && m_through == term.tail(),
                    Status::Unverified, "writer or witness changed; audit required");
        }

        void budget(const LogicalDeliveryEnvelope& envelope, const Bytes& bytes) const {
            require(envelope.origin_sequence == m_through + 1 &&
                    envelope.origin_node_id == m_scope.origin && envelope.destination_db_uuid == m_scope.db &&
                    !envelope.frame.changes.empty(), Status::Unverified, "MXVO missing or foreign envelope");
            require(m_through < m_limits.max_commits &&
                    bytes.size() <= m_limits.history_bytes - m_bytes &&
                    envelope.frame.changes.size() <= m_limits.max_operations - m_ops,
                    Status::Limit, "MXVO retention limit; explicit new baseline required");
        }

        void account(const LogicalDeliveryEnvelope& envelope, const Bytes& bytes) {
            ++m_through;
            m_bytes += bytes.size();
            m_ops += envelope.frame.changes.size();
        }

        LogicalChange encode(const Mutation& change) const {
            require(change.type != Mutation::Type::Clear || change.key.empty(),
                    Status::Configuration, "MXVO clear must have an empty key");
            require((change.type != Mutation::Type::Clear && change.type != Mutation::Type::Remove) ||
                    change.value.empty(), Status::Configuration,
                    "MXVO clear/delete must have an empty value");
            check_size("key", change.key.size(), m_key_limit);
            if (change.type == Mutation::Type::Append)
                check_size("event", change.value.size(), m_event_limit);
            switch (change.type) {
                case Mutation::Type::Put: return m_map_adapter->make_upsert(change.key, change.value);
                case Mutation::Type::Remove: return m_map_adapter->make_delete(change.key);
                case Mutation::Type::Clear: return m_map_adapter->make_clear();
                case Mutation::Type::Append: return m_event_adapter->make_append(change.key, change.value);
            }
            throw Error(Status::Configuration, "MXVO invalid mutation");
        }

        ILogicalTableAdapter& adapter(const LogicalChange& change) const {
            ILogicalTableAdapter* target = m_map_adapter.get();
            if (change.schema.kind == LogicalTableKind::KeyOrderedMultiValue)
                target = m_event_adapter.get();
            const auto ref = target->schema_ref();
            require(change.flags == 0 && ref.kind == change.schema.kind &&
                    ref.schema_id == change.schema.schema_id && ref.schema_version == change.schema.schema_version,
                    Status::Unverified, "MXVO foreign schema");
            return *target;
        }

        using Values = std::map<std::string, std::vector<std::string>>;
        void reconstruct(const LogicalChange& change, Values& rows, Values& events) const {
            (void)adapter(change);
            const bool append = change.schema.kind == LogicalTableKind::KeyOrderedMultiValue;
            if (!append && change.opcode == opcode_value(KeyValueTableLogicalOpcode::Clear)) {
                require(change.payload.empty(), Status::Unverified, "MXVO invalid clear");
                rows.clear();
                return;
            }
            detail::BlobPayloadCursor reader(change.payload);
            const auto key = StringCodec::decode(reader.read_blob("MXVO key"));
            if (!append && change.opcode == opcode_value(KeyValueTableLogicalOpcode::Delete)) {
                rows.erase(key);
            } else {
                const auto value = StringCodec::decode(reader.read_blob("MXVO value"));
                if (append && change.opcode == opcode_value(KeyOrderedMultiValueLogicalOpcode::AppendOne))
                    events[key].push_back(value);
                else if (!append && change.opcode == opcode_value(KeyValueTableLogicalOpcode::Upsert))
                    rows[key].assign(1, value);
                else throw Error(Status::Unverified, "MXVO invalid logical opcode");
            }
            reader.ensure_end("MXVO payload");
        }

        static bool same(const MDBX_val& raw, const std::string& expected, std::size_t offset = 0) {
            return raw.iov_len == expected.size() + offset &&
                (expected.empty() ||
                 std::memcmp(static_cast<const char*>(raw.iov_base) + offset,
                             expected.data(), expected.size()) == 0);
        }

        // A corrupt store must not control an allocation through a row size.
        // Compare in cursor order against the independently bounded model.
        static void compare(MDBX_txn* txn, const char* name, bool events, const Values& expected) {
            MDBX_dbi dbi;
            const auto flags = events ? MDBX_DUPSORT : MDBX_DB_DEFAULTS;
            check_mdbx(mdbx_dbi_open(txn, name, flags, &dbi), "MXVO compare DBI");
            MDBX_cursor* raw = nullptr;
            check_mdbx(mdbx_cursor_open(txn, dbi, &raw), "MXVO compare cursor");
            std::unique_ptr<MDBX_cursor, decltype(&mdbx_cursor_close)> cursor(raw, mdbx_cursor_close);
            MDBX_val key{}, value{};
            for (const auto& group : expected) {
                std::size_t index = 0;
                for (const auto& row : group.second) {
                    const auto rc = mdbx_cursor_get(raw, &key, &value, MDBX_NEXT);
                    require(rc == MDBX_SUCCESS && same(key, group.first) &&
                            same(value, row, events ? 8u : 0u) &&
                            (!events || detail::read_u64_be(
                                static_cast<const std::uint8_t*>(value.iov_base)) == index),
                            Status::Unverified, "MXVO durable data diverged");
                    ++index;
                }
            }
            require(mdbx_cursor_get(raw, &key, &value, MDBX_NEXT) == MDBX_NOTFOUND,
                    Status::Unverified, "MXVO additional durable data");
        }

        void audit_routes(MDBX_txn* txn, Lease& term, std::uint64_t end) {
            using Box = LogicalOutboxStore;
            Box box(m_conn->env_handle());
            MDBX_cursor* ptr = nullptr;
            check_mdbx(mdbx_cursor_open(txn, box.handle(txn), &ptr), "MXVO outbox cursor");
            std::unique_ptr<MDBX_cursor, decltype(&mdbx_cursor_close)> cursor(ptr, mdbx_cursor_close);
            // Metadata precedes pending rows in this store. Exhaustively
            // check even idle routes before reusing a previous endpoint.
            MDBX_val key{}, value{};
            std::map<NodeId, Box::RouteMetadata> routes;
            int rc;
            while ((rc = mdbx_cursor_get(ptr, &key, &value, MDBX_NEXT)) == MDBX_SUCCESS) {
                const auto identity = Box::decode_route(key);
                const auto& id = identity.receiver;
                require(identity.destination == m_scope.db && id != m_scope.origin,
                        Status::Configuration, "MXVO wrong route");
                if (Box::is_route_metadata_key(key)) {
                    const auto meta = Box::decode_metadata(value);
                    require(!is_zero_sync_id(term.owner(id)) &&
                            meta.origin_node_id == m_scope.origin && meta.known_tail != 0 &&
                            meta.known_tail <= end, Status::Unverified, "MXVO foreign route progress");
                    require(routes.size() < m_limits.max_receivers, Status::Limit,
                            "MXVO route inventory exceeds receiver limit");
                    routes.emplace(id, meta);
                    auto route = std::make_shared<Route>();
                    route->retained = true;
                    m_routes.emplace(id, route);
                } else {
                    auto route = routes.find(id);
                    const auto index = Box::decode_entry_sequence(key);
                    require(route != routes.end() && index == ++route->second.acknowledged_through &&
                            index <= route->second.known_tail, Status::Unverified,
                            "MXVO missing durable projection");
                    const auto bytes = term.read(index);
                    require(value.iov_len == bytes.size() && !bytes.empty() &&
                            !std::memcmp(value.iov_base, bytes.data(), bytes.size()),
                            Status::Unverified, "MXVO divergent pending envelope");
                }
            }
            if (rc != MDBX_NOTFOUND) check_mdbx(rc, "MXVO outbox read");
            for (const auto& route : routes)
                require(route.second.acknowledged_through == route.second.known_tail,
                        Status::Unverified, "MXVO incomplete durable projection");
        }

        void audit(MDBX_txn* txn, Lease& term, bool fresh) {
            const auto end = position(txn);
            const auto writer_end = term.tail();
            require(end <= writer_end && (!writer() || end == writer_end),
                    Status::Unverified, "MXVO restored writer, receiver or authority mismatch");
            require(fresh || writer() || end >= term.floor(m_local), Status::NewTarget,
                    "receiver rolled back before a confirmed position");
            require(end <= m_limits.max_commits, Status::Limit, "MXVO history exceeds audit budget");
            LogicalJournalStore journal(m_conn->env_handle());
            LogicalDeliveryStore markers(m_conn->env_handle());
            require(entries(txn, "_mdbxc_logical_delivery") == (writer() ? 0u : end) &&
                    entries(txn, "_mdbxc_logical_delivery_order") == (writer() || !end ? 0u : 1u),
                    Status::Unverified, "missing or foreign ordered evidence");
            if (writer()) {
                require(journal.is_initialized(txn) &&
                        entries(txn, "_mdbxc_logical_journal") == end + (end ? 2u : 1u),
                        Status::Unverified, "pruned, foreign or extra journal entries");
                audit_routes(txn, term, end);
            } else {
                require(entries(txn, "_mdbxc_logical_outbox") == 0,
                        Status::Unverified, "replica holds a foreign route");
            }
            Values rows, events;
            while (m_through < end) {
                const auto bytes = term.read(m_through + 1);
                const auto envelope = LogicalDeliveryEnvelopeCodec::decode(bytes, &m_bounds);
                budget(envelope, bytes);
                // Both stores compare exact history but signal a mismatch
                // with different exception types. Keep I/O failures separate.
                try {
                    if (writer()) journal.verify_envelope(txn, envelope, &m_bounds);
                    else require(markers.contains(txn, envelope, &m_bounds), Status::Unverified,
                                 "MXVO replay marker lost");
                } catch (const Error&) {
                    throw;
                } catch (const MdbxException& error) {
                    throw Error(Status::Storage, error.what());
                } catch (const std::invalid_argument& error) {
                    throw Error(Status::Unverified, error.what());
                } catch (const std::runtime_error& error) {
                    throw Error(Status::Unverified, error.what());
                }
                for (const auto& change : envelope.frame.changes)
                    reconstruct(change, rows, events);
                account(envelope, bytes);
            }
            compare(txn, "rows", false, rows);
            compare(txn, "events", true, events);
        }
