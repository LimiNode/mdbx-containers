# Changelog

All notable changes to this project will be documented in this file.

## Unreleased

- Correctness fixes in the development stack: recheck missing map-proxy
  keys inside the writer and reject partial hashed updates after failure.
  Roll back borrowed writers on error. Validate configuration, native names
  and effective durability on open; do not infer power-loss behavior from
  successful flag checks.
- Checked storage: add byte vectors and a distinct zero-key singleton
  profile. A generic map cannot substitute for a singleton. Older readers
  reject that new kind. A custom payload still needs an application codec
  agreement; there is no automatic conversion from a legacy database.
- Experimental Sync: retain evidence of pruned positions, recheck import
  targets on publication and account for both operation and byte limits.
  `StopWorker` also stops on a non-retryable `BatchTooLarge`; default backoff
  remains unchanged. Align endpoint bounds before retrying an atomic batch.
- Experimental MXVO/1: separate verified progress from read lag during
  ingest. Use an independent witness and externally fenced ownership. This
  does not add automatic promotion or fork detection to ordinary raw Sync.
  Include `sync/adapters.hpp` explicitly when using unrelated adapters
  alongside `sync/verified.hpp`.
- Storage (experimental): [checked maps](guides/table-api-guide.md#checked-map-setup)
  require an exclusive, marked store. Unchecked opens do not validate
  unmarked legacy data. Rebuild consumers; assignment through `BaseTable&`
  is no longer public. Manual Windows builds using `Connection` need
  `bcrypt` even with Sync disabled.
- Custom comparators: preserve stored key bytes on ordinary upserts and
  capture. Inconsistent raw representatives reject the writer; see
  [replication limits](guides/sync-table-coverage.md).

- Tables: resume a bounded `KeyValueTable<std::string, std::string>` prefix
  scan from a full key in either direction. On a strict binding, the boundary
  probe does not charge a neighboring row against record or byte limits.
- Breaking C++ API: `Config` is no longer an aggregate. Replace positional
  lists and C++20 designated initializers with default construction and
  named assignments. This prevents a positional `read_only` option from
  silently initializing a different field. The constructor itself does not
  change the defaults; additional data members change the layout below.
- Storage: reject table and `TableSequence` access and managed writer restart
  after their environment closes, even if a DBI number is reused. A terminal
  close error still retires the environment; `MDBX_BUSY` preserves it. Rebuild
  all consumers together: C++ object layouts changed, not the database format.
- Numeric keys: `deserialize_key` rejects out-of-domain integers (including
  bool), NaN ranks and the noncanonical negative-zero rank. Valid key bytes,
  ordering and flags are unchanged. This is not a storage-format check:
  raw replication and point lookups may not decode stored keys.
- Packaging: `main` is now `2.0.0-dev`, not a 1.x update. Select a pinned
  development installation with `mdbx_containers_DIR` and explicitly opt in
  with `MDBXC_ALLOW_PRERELEASE=ON`; versioned requests still reject it.
  See [release channels](guides/build-and-test.md#release-channels).
- Tables: `KeyValueTable::create_only` creates named maps and small initial
  rows in one caller-owned writer. After commit, use `open_existing` with a
  reader and reuse the map. Raw incremental replication captures seed
  writes, not empty DBI creation or the source's `TableSequence` counter.
- C++17 source compatibility: `Config` has 18 fields. The 17th is
  `track_table_bindings`; enable it before an ordinary or managed sync first
  open if a strict open must follow. The 18th is `storage_mode` (default
  `Unchecked`); binding evidence does not prove a storage codec. The separate inspection changes in
  #350 added `TableInfo::last_modification` (7 to 8 fields) and
  `EnvironmentInfo::catalog_last_modification` (16 to 17). Update positional
  structured bindings or prefer named fields. Rebuild consumers together.

- Sync: add a raw-only `FullSnapshotCodec` export/import boundary with immutable
  source-tail, replacement-scope, manifest-version, and continuation fields.
  `PullRequest`/`PullResponse` now carry explicit snapshot session state and
  chunk pages; this changes the unreleased `TransportMessageCodec` wire version
  from 4 to 5. `SyncEngine` materializes bounded, stable source pages in two
  explicit scopes: configured `ManifestOnly` replacement copies only its
  manifest DBIs and never advances global raw-sync progress; automatic
  `CompleteUserDatabase` inventory replaces all named non-reserved user DBIs
  and atomically bootstraps `_mdbxc_applied` from the immutable source tail.
  Complete snapshots fail closed when a source has persistent logical-sync
  state: schema markers, ordered-delivery frontiers, replay markers or pruning
  watermarks, and durable outbox state require a separate logical snapshot
  protocol. With durable staging enabled, a complete raw import can resume
  after a receiver-only restart while the source session remains live.
  This does not extend to an exporter restart or to a logical snapshot.
- Sync: add opt-in `SyncWorker` fallback for `SnapshotRequired`. It starts a
  new empty-cursor `CompleteUserDatabase` source session and drains the bounded
  fresh-replica importer through its final atomic commit. `ManifestOnly` remains
  a manual physical replacement mode. On a dedicated fresh replica,
  `bootstrap_raw_source` explicitly starts with a complete baseline even
  without a journal gap. `raw_cut_confirmed` does not prove continuity or
  authorize reads. See [recovery](docs/sync-recovery.md).
- Sync: document the authoritative-baseline and multi-origin conflict
  boundary for ordered schema-v2. Baseline import and concurrent multi-writer
  resolution remain design-only and are not exposed as partial APIs.
- Sync: specify the global delivery/recovery horizon required before ordered
  tombstone compaction can be enabled. Local ACKs, time-based retention, and
  local outbox state remain insufficient, so no compaction API is exposed yet.

- Added an opt-in transaction-bound ordered key-index proof for trusted
  destructive selector resolution. The default full reverse validation remains
  the fail-closed fallback; trusted selector calls still enforce their bounds
  and physical/state point checks, and stale or foreign proofs are rejected.
  Proofs now carry a non-reusable session lifetime token, and their complete
  materialized ID set is bounded by `max_selected_elements`.
- Added `KeyMultiValueTable::erase_one()` and schema-v2 logical
  `EraseOneValue`. Schema v2 typed multivalue capture supports
  multiplicity-preserving `reconcile()` by publishing exact surplus deletes and
  missing inserts; schema v1 remains limited to its original operation set.
- Added bounded `erase_at()`, `erase_value()`, `erase_key()`, and `clear()` selector
  expansion to destructive ordered capture. They resolve canonical logical-codec
  selectors to exact immutable ids before mutation and emit only `EraseElement`
  operations.
- Reused prevalidated bounded ordered candidates during mutation, avoiding a
  repeated full state scan after every selected exact erase while preserving one
  scan budget for remaining primary, index, and state reads.
- Added persistent `OrderedElementId` and state-store primitives for the
  initial destructive `KeyOrderedMultiValueTable` logical schema v2.
- Added a schema-version-2 destructive logical adapter for
  `KeyOrderedMultiValueTable`, with transactional append/erase, durable
  element identity, batch duplicate rejection, and per-key parity checks.
- Added typed destructive ordered capture that coalesces local append/erase
  pairs and commits table state with an ordered logical outbox envelope.
- Added `KeyOrderedMultiValueTableLogicalAdapter` for append-only logical
  apply through ordered delivery. It preserves repeated values and per-key
  append order for the schema marker's authoritative origin. Its typed capture
  session atomically commits local appends plus an ordered outbox envelope;
  destructive operations use the separate schema-v2 adapter.
- Restricted `KeyOrderedMultiValueTableLogicalAdapter` to its fixed
  schema-version-1 append payload contract. Future destructive ordered
  semantics require a separate versioned adapter.
- Added batch preflight to `ILogicalTableAdapter`. Existing adapters retain
  per-change preflight behavior by default; adapters with frame-local
  invariants can validate a non-owning schema-local batch view before apply
  without copying logical payload bytes.
- Ordered logical schemas now persist an explicit authoritative origin in
  `_mdbxc_sync_schema`. Ordered delivery validates that binding before replay
  marker insertion or adapter callbacks, so independent origins cannot append
  one ordered dataset in arrival-dependent order. Older ordered markers must
  be migrated explicitly before ordered delivery; duplicate deliveries now
  require their exact replay marker and fail closed after that marker is
  pruned.
- Added an ordered-delivery requirement to the logical adapter contract.
  Existing adapters keep the default unrestricted behavior; append-history
  adapters can reject direct logical frames and unordered delivery before
  preflight or mutation.
- Fixed `LogicalDeliveryStore` probing of absent optional DBIs. It now checks
  the main DB before attempting a read-only named-DBI open, so a missing
  logical-delivery watermark remains a normal legacy-layout condition in both
  Debug and Release builds.
- Added negotiated `CumulativeAcknowledgement` for ordered logical delivery.
  Sender outbox metadata now exposes a durable known-tail bound, allowing a
  receiver-ahead duplicate acknowledgement to clean a verified contiguous
  prefix after sender restart. Legacy envelope-only delivery peers remain on
  the conservative exact-sequence acknowledgement contract.
- Added capability-gated ordered logical delivery dispatch through
  `ILogicalDeliveryPeer`, including the in-process `DirectLogicalDeliveryPeer`.
  Valid cumulative acknowledgements clean the matching sender outbox prefix;
  receiver-side ordered marker pruning is explicit and bounded by its persisted
  contiguous frontier.
- Added persisted receiver-side ordering for the `OrderedDelivery` capability.
  `SyncEngine::apply_ordered_logical_delivery_envelope()` accepts only the next
  contiguous sequence per remote origin, returns a cumulative acknowledgement,
  treats duplicates as no-ops, and reports gaps as retryable without adapter
  mutation. `_mdbxc_logical_delivery_order` is created as a committed sync
  system store; it requires one additional `Config::max_dbs` slot.
- Added the versioned `LogicalDeliveryProtocol` wire contract with capability
  hello, nested delivery, and cumulative acknowledgement messages. The first
  optional capability is `OrderedDelivery`; unknown capability bits are not
  negotiated implicitly. Existing HTTP/WebSocket/raw pull-push transports do
  not advertise this contract until the ordered receiver path is available.
- Added `_mdbxc_logical_outbox` and the sender-side
  `SyncEngine::enqueue_logical_delivery()` lifecycle for future ordered logical
  delivery. The outbox persists independent monotonic streams per destination,
  lists pending envelopes in numeric order, and atomically removes an
  acknowledged prefix through `acknowledge_logical_deliveries()`. It is a local
  durable queue only: transport capability negotiation, receiver ordering, and
  wire acknowledgements remain subsequent protocol work. Sync environments now
  reserve one additional named-DBI slot in `Config::max_dbs` for the committed
  `_mdbxc_logical_outbox` system store.
- Added explicit logical-delivery replay-marker pruning with persistent
  per-origin watermarks. `SyncEngine::prune_logical_delivery_markers()` lazily
  creates its watermark DBI, removes acknowledged markers atomically, and turns
  later replay at or below the saved boundary into a stale no-op. Deployments
  that use pruning need one additional `Config::max_dbs` slot; callers remain
  responsible for deriving a safe boundary from their own
  delivery/acknowledgement protocol.
- Added an opt-in typed `LogicalCaptureSession` to
  `KeyTableLogicalAdapter`. It owns one writable transaction, suppresses raw
  capture, emits logical insert/delete changes only for successful local
  membership mutations, records explicit clear requests, and publishes pending
  changes only after commit.
- Added a non-blocking `Archcheck` GitHub Actions workflow that runs
  `archcheck --diff` through a pinned official action as an advisory
  architecture signal on pull requests, including stacked PRs, and manual
  dispatch.
- Added a persistent sync schema registry store for future logical table
  adapters. The registry records logical schema ids, table kinds, schema
  versions, and canonical sorted unique owned DBI names without enabling
  logical replication yet. `SyncEngine::register_logical_schema()` is the
  normal committed setup entry point for application schema markers.
  `SyncEngine::migrate_logical_schema()` provides an explicit exact-preflight
  marker replacement lifecycle without migrating user data or old changelog
  entries.
- Added public `ChangeDomain`, `LogicalSchemaRef`, and `LogicalChange` model
  types for future logical table adapters. The current wire codec remains
  raw-DBI only.
- Added `LogicalChangeFrame` and `LogicalChangeFrameCodec` as a strict
  little-endian binary frame for explicit logical sync paths. The frame is a
  payload container only: destination routing, origin ordering, and replay
  protection remain the responsibility of an external delivery envelope or
  caller-owned transport contract. Transport pull/push DTOs remain raw-DBI only
  until a later capability-gated PR wires logical delivery into transport
  exchange. The decoder fails closed for unsupported versions, mandatory flags,
  reserved change flags, malformed schema refs, oversized counts, trailing
  bytes, and configured schema or payload bounds. Codec tests also cover
  encode-side bounds and a literal whole-frame golden vector.
- Added explicit `SyncEngine::apply_logical_frame()` and
  `SyncEngine::apply_logical_frame_bytes()` helpers so decoded or encoded
  logical frames can be applied through the existing engine-owned logical
  adapter path. Malformed frame bytes return a failure result before adapter
  preflight or mutation, while apply-stage exceptions are reported separately
  from decode failures.
- Added `sync_23_key_value_logical_frame.cpp` to demonstrate the explicit
  `KeyValueTable` logical capture-session -> logical frame codec -> replica
  apply workflow.
- Added `LogicalDeliveryEnvelope`, `LogicalDeliveryEnvelopeCodec`, and the
  `_mdbxc_logical_delivery` replay marker store. `SyncEngine` can now apply a
  delivery envelope with destination db uuid validation and atomic persisted
  deduplication in the same transaction as logical adapter mutations. Replay
  markers use fixed-size MDBX keys, bind the full delivery identity to
  canonical nested frame bytes, reject identity collisions with different
  payloads, preserve caller codec bounds during marker creation, and skip
  self-origin loopback envelopes as successful no-ops. Read-only marker
  inspection helpers expose marker counts and delivery identity metadata for
  diagnostics and future lifecycle work after validating persisted marker
  key/value consistency. A stateless delivery order helper can classify an
  envelope sequence against a caller-owned expected next sequence, but it does
  not identify duplicates. Persisted ordering and marker retention remain
  external/future lifecycle contracts.
- Added `ISyncCaptureSink::record_change_op(MDBX_txn*, const ChangeOp&)` as the
  preferred capture entry point. The previous raw-field callback remains the
  source-compatible abstract sink contract; new full-`ChangeOp` sinks can
  derive from `FullChangeSyncCaptureSink`. Capture record or flush failures now
  prevent committing the affected explicit transaction, and unmanaged raw
  writable `MDBX_txn*` calls are rejected while sync capture is attached.
- Added `ILogicalTableAdapter` and `LogicalTableRegistry` scaffolding for
  future two-phase logical table preflight/apply support. Apply exceptions are
  converted to failure results so the caller-owned transaction can be aborted.
  `SyncEngine::apply_logical_changes()` now provides an explicit engine-owned
  logical apply path. Adapters expose an explicit `primary_dbi()` contract, and
  engine logical apply validates both the primary DBI and the canonical owned
  DBI set against the persistent schema marker before adapter preflight. The
  default primary keeps existing single-DBI adapters source-compatible;
  multi-DBI adapters must override it explicitly. The transport pull/push wire
  format remains raw-DBI only.
- Added `KeyValueTableLogicalAdapter` as the first concrete logical adapter
  helper for explicit engine or registry logical apply usage.
  It covers typed upsert/delete/clear payloads for `KeyValueTable` with
  explicit key/value codec tags, including little-endian signed/unsigned
  integer wire codecs up to 64 bits, bool, and string codecs. Incoming logical
  apply suppresses local raw capture for the affected transaction. The adapter
  also provides an opt-in transaction-bound logical capture session that
  validates the persistent schema marker before local mutation, buffers typed
  local changes, and publishes them only after successful commit. Transport
  pull/push remains raw-DBI only.
- Added `KeyTableLogicalAdapter` for explicit apply-side logical
  insert/delete/clear operations on `KeyTable`. It reuses the existing explicit
  key codec tags and validates the persistent single-DBI schema marker through
  the normal engine logical apply path. Typed local capture for key-only tables
  remains future work.
- Documented the staged logical sync contract: schema marker, logical wire
  frame, adapter preflight/apply, then capture. Deferred logical tables still
  require single-writer or application-serialized conflicting writes until a
  causal conflict model exists.
- Earlier unreleased wire change (v4, superseded by v5 above):
  Response DTOs include `SyncResponseErrorCode` plus `error_retryable` after
  the human-readable error string, and pull request DTOs include
  `max_single_batch_bytes` after the full-snapshot flag.
- Clarified `PullRequest::max_bytes` as a soft page budget and added
  `PullRequest::max_single_batch_bytes` plus `BatchTooLarge` rejection for
  retained changelog batches that exceed the hard per-batch limit.
- Added `SyncResponseErrorCode::SnapshotRequired` so pull requests behind
  retained changelog history fail explicitly instead of streaming
  non-contiguous batches.
- Breaking API behavior change: `VectorStore` collection names are now
  validated instead of lossy-sanitized. Names must be non-empty and contain
  only ASCII letters, digits, `_`, and `-`.
- Added `Connection::sync_apply_generation()` and made already-open
  `VectorStore` instances lazily refresh their RAM index between completed
  operations after successful remote sync apply commits.
- Added a connection-level sync apply/read barrier so cache-backed
  `VectorStore` operations do not run concurrently with remote
  `SyncEngine::handle_push()` apply commits; one `VectorStore` instance still
  serializes its own public methods.
- Added optional bucket caps and expired-bucket eviction to
  `FixedWindowHttpRateLimitPolicy`.
- Added `WebSocketSyncChannelConfig::exchange_timeout` for the ready-made
  Simple-WebSocket client binding.
- Added installed-package fallback for lowercase `mdbxConfig.cmake` and common
  libmdbx target-name variants.
- Added `CodecBounds` knobs to ready-made Simple-Web HTTP, Simple-WebSocket,
  and Kurlyk HTTP transport configs so oversized concrete transport bodies are
  rejected before sync codec decode.
- Breaking API cleanup: removed the historical
  `SyncEngine::pull_full_snapshot()` compatibility wrapper. Use
  `SyncEngine::pull_changelog_page()` for retained changelog replay.
  Full snapshots use the separate session and import APIs above.
- Breaking storage-format change: signed integral keys stored with
  `MDBX_INTEGERKEY` now use an order-preserving unsigned rank representation
  instead of raw signed bytes. Existing DBIs created with older signed integer
  key encoding must be rebuilt.
- Breaking storage-format change: all integral key types with `sizeof(T) <= 8`
  now use `MDBX_INTEGERKEY`; narrow integer and character-code-unit keys use
  canonical 4-byte storage, `long`/`long long` keys use canonical 8-byte
  storage, and wider integral keys use a bytewise order-preserving encoding.
  Existing development DBIs using older bytewise integral key storage must be
  rebuilt.
- Breaking storage-format change: floating-point keys now canonicalize `-0.0`
  and `+0.0` to one physical zero key and reject NaN keys. Existing
  development DBIs containing older `-0.0` or NaN keys must be rebuilt.

### Development milestone 1.0.2 — 2026-05-02 (not a release tag)
- Added this changelog to track release history in a compact, release-oriented format.
- Moved bundled dependency infrastructure from `libs/` to `external/`, including the `external/libmdbx` submodule path and related CMake references.
- Removed the unused `MDBXC_BUILD_STATIC_LIB` option and made `mdbx_containers` always build as a header-only CMake `INTERFACE` target.
- Kept examples, tests, and installed consumers linking through `mdbx_containers`, with MDBX propagated through the target interface.
- Updated bundled MDBX dependency documentation to describe `MDBXC_DEPS_MODE=BUNDLED`, `SYSTEM`, and `AUTO` behavior around `external/libmdbx`.
- Added ODR/ABI warnings to `README.md` and `README-RU.md` for projects that mix C++ standards, structure packing, or feature macro configurations across translation units.
- Hardened header-only ODR behavior by keeping `check_mdbx()` inline in the public utility header.
- Fixed string-container deserialization overload selection for `std::set<std::string>` and `std::unordered_set<std::string>`.
- Expanded key-value container tests for string sequence containers, string set containers, and set-like trivially copyable containers in both Debug and Release builds.
- Fixed ASan test wiring so sanitizer flags and test environment are enabled only when the toolchain actually supports ASan.
- Refreshed README, README-RU, Doxygen pages, and agent guidance to match the current public API surface.
- Clarified that `KeyValueTable` and `AnyValueTable` are implemented APIs, while `KeyTable` and `KeyMultiValueTable` remain placeholder headers.
- Clarified that `AnyValueTable` type-tag prefix verification is not fully implemented yet and should not be treated as complete runtime type safety.
- Made project philosophy documentation English-only and kept the Russian project overview in `README-RU.md`.
- Added and updated English agent guidance under `guides/`, including codebase orientation, build/test notes, implementation notes, coding style, and commit conventions.
- Added `include/mdbx_containers/Backup.hpp` exposing `BackupMode` and `BackupOptions` (compact, throttle MVCC, no flush, force dynamic size).
- Added `Connection::backup_to(path, options)` as a thin wrapper over `mdbx_env_copy` for whole-environment backup; the connection mutex is held for the duration of the copy.
- Added `Connection::sync_to_disk(force, nonblock)` as a thin wrapper over `mdbx_env_sync_ex`; treats both `MDBX_SUCCESS` and `MDBX_RESULT_TRUE` as success.
- Added `examples/backup_basic_example.cpp` and `tests/test_backup.cpp` covering compact backup, normal backup with explicit target removal, sync_to_disk, read-only sync_to_disk rejection, and C++17 directory-mode backup.
- Bumped the project version to `v1.0.2`.

## [v1.0.1] - 2025-08-21
- Added C++11 compatibility coverage across public headers, tests, and examples.
- Added C++11 fallback APIs for `AnyValueTable` and expanded tests for storing multiple value types.
- Added support for trivially copyable `std::set` values and `std::bitset<N>` key serialization examples.
- Reworked serialization scratch storage to avoid `thread_local` STL buffers and MinGW/Windows thread-shutdown crashes.
- Added `SerializeScratch` for MDBX value backing storage and documented its lifetime constraints for agents.
- Refactored CMake dependency handling with unified `MDBXC_DEPS_MODE` behavior and feature flags.
- Added path resolution tests for `relative_to_exe` and `no_subdir`.
- Improved CI coverage for MinGW/MSYS2 builds, CTest execution, full libmdbx history/tag availability, and documentation publishing.
- Fixed bundled libmdbx handling when git tags are missing and `VERSION.json` must be kept as a fallback.
- Fixed concurrency race coverage in `kv_container_all_types_test`.
- Documented `AnyValueTable`, configuration behavior, table usage, and C++ version differences in README and Doxygen pages.
- Clarified that `KeyTable` and `KeyMultiValueTable` were not implemented yet.
- Expanded Doxygen comments for core, table, path, transaction, and BaseTable APIs.
- Added repository coding style, naming, Doxygen, and build/test guidance for agents.
- Clarified Windows/MSVC support status and refreshed build instructions.
- Bumped the project version to `v1.0.1`.

## [v1.0.0] - 2025-07-30
- Initial public release of the header-only MDBX Containers library.
- Added `KeyValueTable` for map-like persistent key-value storage over libmdbx.
- Added connection, configuration, transaction, and base-table infrastructure.
- Added serialization helpers for primitive, trivially copyable, string, byte-vector, STL-container, and custom `to_bytes()`/`from_bytes()` data shapes.
- Added automatic and manual transaction workflows around MDBX operations.
- Added examples for key-value usage, manual transactions, multiple tables, custom structs, and configuration initialization.
- Added tests for raw MDBX integration, key-value containers, path utilities, and utility serialization behavior.
- Added Doxygen configuration, groups, custom documentation styling, and generated documentation support.
- Added English and Russian README files, MIT license metadata, NOTICE, and bundled libmdbx license attribution.
- Fixed libmdbx compatibility by ensuring MDBX stat calls use the stable-branch-compatible argument count.
