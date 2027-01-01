// Private SyncEngine implementation for the opt-in raw bootstrap profile.
// Reconstruct the expected canonical marker rather than allocating from
// untrusted lengths. This records a completed import and subsequent apply
// progress, not the contents of user rows or proof of the sender's history.

        std::vector<std::uint8_t> raw_baseline_bytes(
                MDBX_txn* txn, MetaStore& meta, const NodeId& source, bool verifying,
                const PushRequest* applying = nullptr) const {
            const DbId db = meta.get_db_uuid(txn);
            const NodeId target = meta.get_node_id(txn);
            if (is_zero_sync_id(db) || is_zero_sync_id(source) ||
                is_zero_sync_id(target) || source == target) {
                throw std::logic_error("raw bootstrap identities are invalid");
            }
            RawTableStats stats;
            const auto manifest = enumerate_user_snapshot_manifest(txn, &stats);
            if (applying != nullptr) {
                for (const auto& batch : applying->batches) {
                    for (const auto& op : batch.ops) {
                        if (stats.count(op.dbi_name) == 0u) {
                            throw std::logic_error(
                                "raw bootstrap requires a fixed table inventory");
                        }
                    }
                }
            }
            const SyncCursor applied = read_applied_cursor(txn, SyncCursor());
            const CodecBounds bounds;
            if (manifest.empty() || manifest.size() > bounds.max_snapshot_manifest_entries ||
                applied.last_seq_by_origin.size() > bounds.max_cursor_origins) {
                throw std::length_error("raw bootstrap inventory or cursor outside bounds");
            }
            const std::uint8_t version = 1u;
            std::vector<std::uint8_t> bytes(1u, version);
            bytes.insert(bytes.end(), source.begin(), source.end());
            bytes.insert(bytes.end(), target.begin(), target.end());
            bytes.insert(bytes.end(), db.begin(), db.end());
            detail::append_u32_le(bytes, static_cast<std::uint32_t>(manifest.size()));
            // Only inspect committed modification IDs in a pinned reader or
            // at admission to a fresh writer. A complete import claims mode;
            // every later apply advances _applied in the very same commit as
            // user rows. A newer user DBI is evidence of an out-of-band edit.
            std::uint64_t last_apply = 0u;
            if (verifying) {
                last_apply = (std::max)(stats.at("_mdbxc_receiver_mode").ms_mod_txnid,
                                       stats.at("_mdbxc_applied").ms_mod_txnid);
                if (last_apply == 0u) {
                    throw std::logic_error("raw bootstrap lacks a committed progress fence");
                }
            }
            for (const auto& entry : manifest) {
                if (entry.dbi_name.empty() || entry.dbi_name.size() > bounds.max_dbi_name_len) {
                    throw std::length_error("raw bootstrap DBI name outside bounds");
                }
                const auto& stat = stats.at(entry.dbi_name);
                if (verifying && (stat.ms_mod_txnid > last_apply ||
                                  (stat.ms_entries != 0u && stat.ms_mod_txnid == 0u))) {
                    throw std::logic_error("raw bootstrap cannot confirm user table continuity");
                }
                detail::append_u32_le(bytes, static_cast<std::uint32_t>(entry.dbi_name.size()));
                bytes.insert(bytes.end(), entry.dbi_name.begin(), entry.dbi_name.end());
                detail::append_u32_le(bytes, entry.dbi_flags);
                detail::append_u64_le(bytes, stat.ms_entries);
            }
            detail::append_u32_le(bytes, static_cast<std::uint32_t>(applied.last_seq_by_origin.size()));
            for (const auto& entry : applied.last_seq_by_origin) {
                if (is_zero_sync_id(entry.first) || entry.first == target || entry.second == 0u) {
                    throw std::logic_error("raw bootstrap applied cursor is invalid");
                }
                bytes.insert(bytes.end(), entry.first.begin(), entry.first.end());
                detail::append_u64_le(bytes, entry.second);
            }
            return bytes;
        }

        void record_raw_baseline(MDBX_txn* txn, const NodeId& source) const {
            MetaStore meta(m_conn->env_handle());
            meta.open(txn);
            const auto bytes = raw_baseline_bytes(txn, meta, source, false);
            meta.write_raw_baseline(txn, bytes.data(), bytes.size());
        }

        bool verify_raw_baseline(MDBX_txn* txn, const NodeId& source,
                                 const PushRequest* applying = nullptr) const {
            MetaStore meta(m_conn->env_handle());
            meta.open(txn);
            if (source == meta.get_node_id(txn) || has_persistent_logical_state(txn) ||
                !meta.changelog_floors(txn).empty() ||
                existing_user_dbi_has_entries(txn, "_mdbxc_changelog") ||
                existing_user_dbi_has_entries(txn, "_mdbxc_origins")) {
                throw std::logic_error("raw bootstrap requires a dedicated replica");
            }
            MDBX_val current;
            ReceiverReplicationModeStore mode(m_conn->env_handle());
            ReceiverReplicationModeState state;
            const bool claimed = mode.open_existing(txn) &&
                mode.get(txn, meta.get_db_uuid(txn), state);
            if (!meta.read_raw_baseline(txn, current)) {
                if (claimed || existing_user_dbi_has_entries(txn, "_mdbxc_applied")) {
                    throw std::logic_error("raw bootstrap has progress without a baseline");
                }
                return false;
            }
            const auto expected = raw_baseline_bytes(txn, meta, source, true, applying);
            if (!claimed || state.mode != ReceiverReplicationMode::FullGlobal ||
                current.iov_len != expected.size() ||
                std::memcmp(current.iov_base, expected.data(), expected.size()) != 0) {
                throw std::logic_error("raw bootstrap marker does not match replica state");
            }
            return true;
        }

        bool has_raw_baseline(const NodeId& source) const {
            auto txn = m_conn->transaction(TransactionMode::READ_ONLY);
            return verify_raw_baseline(txn.handle(), source);
        }
