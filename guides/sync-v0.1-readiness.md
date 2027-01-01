# Sync v0.1 Readiness Checklist

This checklist records the current sync surface after the transport, worker,
and example hardening pass. It is a release-readiness map, not a stability
promise: sync remains experimental and opt-in through `MDBXC_SYNC_ENABLED=1`.
Start with the [sync architecture map](sync-architecture.md) when navigating
the subsystem by source layer or pipeline.
For the table-by-table support status, capture paths, and deferred wrapper
rules, see [Sync table coverage matrix](sync-table-coverage.md).

## Ready For v0.1 Use

- Supported table capture paths are explicit: `KeyValueTable`, `KeyTable`,
  `ValueTable`, `SequenceTable`, and `MetadataTable` writes are captured when a
  `ThreadLocalChangeAccumulator` is attached to the writing `Connection`;
  `SyncCaptureScope` provides RAII attach/restore for write phases.
- `VectorStore` is covered indirectly through its internal `SequenceTable` and
  `KeyValueTable` members for raw physical replication. The explicit schema-v1
  `VectorStoreLogicalAdapter` additionally captures and applies add, erase, and
  clear with explicit record ids across the ids, embeddings, text, and metadata
  DBIs. Both modes require one authoritative or externally serialized writer
  per collection; the logical adapter is not a multi-writer contract. Its
  durable outbox uses the separate capability-gated logical peer protocol, not
  raw pull/push messages.
- Standalone writes become standalone sync batches; an explicit transaction
  spanning multiple supported tables becomes one local atomic batch.
- Reads, scans, vector search, and other non-mutating APIs are not captured.
- Remote apply uses `SyncEngine::handle_push()` and commits one pulled page per
  local transaction.
- `SyncWorker` owns the background pull loop, pagination, cancellation tokens,
  observer callbacks, retry backoff, and optional `Retry-After` backoff hints.
- `SyncWorkerGuard` is available when an application wants one RAII-owned
  background worker session instead of a manual `start()` / `stop()` pair.
- `SyncNodeSession` is available for one common application wiring shape:
  attach capture, start one existing worker, and register an optional remote
  apply observer for the session lifetime.
- `SyncWorker::status()` exposes a thread-safe snapshot for polling UIs,
  health endpoints, and structured logging code that do not subscribe to
  observer callbacks.
- `Connection::add_sync_apply_observer()` provides a post-commit remote apply
  hook for cache invalidation, metrics, and structured logging. Events include
  the unique affected DBI names in first-seen order.
  `add_sync_apply_observer_for_dbis()` optionally restricts callback delivery
  to commits affecting one of the registered local DBI names.
- HTTP and WebSocket framework-neutral seams use `TransportMessageCodec`; DTOs
  do not carry bearer tokens, cookies, remote addresses, request ids, or trace
  ids.
- `DirectSyncPeer`, `HttpSyncPeer`, and `WebSocketSyncPeer` implement the
  separate logical-aware fresh-recovery protocol. It transfers the raw
  baseline together with logical schema, replay, ordering, and
  receiver-specific pending-delivery state; see [Sync Recovery And Full
  Snapshots](../docs/sync-recovery.md).
- Ready-made optional backends exist for Simple-Web HTTP, Simple-WebSocket, and
  Kurlyk/libcurl HTTP through feature-gated provider targets.
- `sync_18_http_node_fleet` exercises the real process boundary. It starts
  separate child processes with independent MDBX environments and exchanges
  sync traffic over loopback HTTP. The CI `HTTP node fleet smoke` job builds and
  runs both its master-replica and mesh scenarios.
- Installed-package smoke tests cover exported transport provider targets and
  provider argument validation.
- Negative wire/transport tests cover malformed DTOs, oversized payloads,
  response/request mixups, auth/policy rejection, retry classification, and
  selected cancellation paths.

## Operational Contracts To Preserve

- `SyncWorker`, `SyncEngine`, `ISyncPeer`, and table objects are caller-owned;
  they must outlive callbacks and in-flight transport calls that can reference
  them.
- `SyncWorker` lifecycle methods `start()`, `stop()`, `join()`, and
  `run_once()` are caller-serialized. State and diagnostics readers are
  thread-safe.
- Transport cancellation is best-effort. `request_stop()` cancels the active
  token and calls `ISyncPeer::request_cancel()`, but shutdown can still wait
  for a transport that ignores cancellation.
- `SyncTransportRetryHint` is advisory. `available=false` means the peer did
  not classify the failure. `available=true, retryable=false` means the peer
  classified the current transport failure as permanent.
- `SyncWorker` keeps retrying permanent transport hints by default for backward
  compatibility. Set `SyncWorkerPermanentFailurePolicy::StopWorker` when a
  permanent hint or a non-retryable `BatchTooLarge` response should stop
  the background loop in `Failed`.
- Authentication, DB allow-list decisions, request ids, trace ids, rate-limit
  headers, HTTP status, and WebSocket close codes remain adapter-local
  metadata.
- `PullRequest::requester` and `PushRequest::sender` still need to match the
  authenticated transport identity before a production endpoint dispatches to
  `SyncEngine`.

## MXVO

Experimental verified Ordered profile, **not** a release or production guarantee.
Use `#include <mdbx_containers/sync/verified.hpp>` explicitly. The standard
`SyncEngine`, `SyncWorker`, raw/Logical endpoints and backup contracts have not
acquired a new recovery guarantee. Do not mix them with a verified file.

| Surface | MXVO/1 boundary |
| --- | --- |
| Identity | One dedicated 4 KiB-page single-file environment per node and partition. Independent nonzero database ID, partition, incarnation of both maps, origin and authority epoch. A different owner term, partition or replaced map needs a new environment. |
| Maps | Fixed schema-v1 byte strings: `rows` (`KeyValueTable`: put/remove/clear); `events` (`KeyOrderedMultiValueTable`: append, preserving order and duplicates per key). No custom comparison, arbitrary ABI payloads, checked storage, native modifications or side writers. |
| Authority | One appointed writer per partition; separate read-only recipients. No concurrent writers under one identity, automatic promotion, active-active conflict handling or cross-partition transaction. |
| Recovery | Replay **from retained genesis** into a new empty recipient with a new ID. A single optional genesis frame carries a bounded application snapshot taken before capture. The two schemas exist even when their maps are empty. No import of source routes, raw images or arbitrary existing files. |
| Channels | Direct or the isolated trusted POSIX loopback example. No automatic HTTP routes, WebSocket, Kurlyk, heterogeneous ABI guarantee or production authentication. |
| Backups | A normal or compact copy is only a candidate. Audit it offline with the independent witness. An older copy is not authority to replace any live node. A missing proof, incomplete state or rollback requires investigation and possibly a fresh baseline. |

### Why there is an external witness

A cloned epoch, a matching sequence and even a matching last envelope cannot
prove history. The caller implements `verified::Authority` **outside both copies**,
retaining exact immutable envelope bytes, current scope, per-node process
nonces, monotone publication floors and attempt-specific durable receipts.
A lease serializes only one partition. It must exclude replacement/revocation
through commit, including by another process, and synchronize concurrent users.
Acquire it before opening a transaction. No network calls, re-entry or changing
the lease while held. Same-partition operations trade concurrency for this fence.
A local write records an external intent before the MDBX commit. An interruption
between the two can leave the witness ahead: stop and reconcile outside the
profile, never shorten history or reuse the sequence. A witness that loses,
forges or rolls back state together with all copies invalidates the guarantee;
a coherent joint rollback without an independent checkpoint is indistinguishable.

### Protocol and progress

1. A new endpoint reserves an unused path. Existing endpoints require a previous
   claim, the exact DBI inventory, schema, identities, durable positions, journal
   or replay evidence and data reconstructed from the witness. Unknown files
   are not repair targets. Provision a different path for every failed attempt.
   Keep the path stable during the initial read-only probe and final exclusive
   open. Existing nodes inherit the stored geometry. A smaller
   `Limits::database_bytes` rejects a larger upper bound before claiming the
   node; it never resizes the existing file to fit. A lock file may change.
2. `Node::commit` is local success only. The journal and all changes commit in
   one writer. Replica application, marker and position commit together. With
   asynchronous dispatch, losing the source before replication can lose locally
   confirmed writes. Zero RPO requires an application-level acknowledgement policy.
3. `dispatch` and the caller-scheduled `verified::Worker::run_once` verify even
   empty routes. A cold round compares the entire retained prefix one envelope
   per request. A live, unchanged pair may reuse the proof. A failed transfer,
   a changed session or expiry invalidates reuse. Data pages follow the stable
   cut; later records remain retained. Network waits hold no MDBX transaction.
   A same-ID route is invalid. The writer projects only after admission, from
   sequence one for a new route. A transport response alone cannot clean pending
   work: a matching durable receipt against that session and attempt, continuous
   queue bytes and bounds at the known tail are required. ACK and cleanup commit
   atomically. No direct acknowledgement, manual pruning, adapter or native
   escape hatch is exposed on this endpoint.
4. `CatchingUp` reports a remaining gap, not permission to read. A newer
   tail alone does not invalidate a verified prefix. Beyond the receiver's
   `Limits::max_lag` (default zero), a matching `Finish` echoes the proved
   position with `CatchingUp` and no body. It does not publish or advance the
   floor. Reuse requires the exact live receipt, unchanged owners, an unexpired
   attempt and a committed writer tail. A transport exception is not that
   receipt. Within the lag limit, a verified receiver may publish the cut;
   the writer still reports `CatchingUp` if it observes a newer tail.
   `Reopen` means close the isolated target, open as `Existing`, and dispatch
   again. First publication requires a reopened verified cut. Initial cutover
   may need a quiet interval if writes keep advancing.
   Only switch readers to the new target after `Complete` and a successful
   `read(H)`. Do not delete the previous target. A restart, expired freshness,
   missing witness, changed owner or unacceptable lag blocks a read. Recheck
   the durable local position with `inspect` on both sides after failures;
   `Round::through` is the last proved round position, not a durable cursor.
5. Retry only `Transport` or `Busy` with bounded scheduling. Start a new round
   for `Revalidate`. Stop on configuration, protocol, size, history, storage or
   authority errors. Keep the witness, peers, hooks and nodes alive through
   the last call; stop scheduling, drain in-flight calls, then destroy nodes.
   One move of a connection or a worker is not a role change.

A cold round checks H retained envelopes on the receiver. A warm round
uses two control requests, D deliveries and one final request if it reaches
the cut: O(D + 1) exchanges independent of H. A lost or doubtful reply
forces another cold proof. A bounded worker cannot catch up if sustained
input exceeds delivery capacity. Monitor both positions and the read policy;
use `read(minimum)` for a required commit even when lag is allowed.

Default ceilings: 4 MiB **encoded request**, 64 MiB retained envelope bytes,
100,000 commits, 1,000,000 operations, 512 MiB database per endpoint,
16 remembered routes and four simultaneous transfers per source. A data page
contains one indivisible commit. The nested codec also limits a batch to
10,000 operations and a logical payload to 4 MiB. Duplicate values include
an eight-byte ordinal and must fit the native page. Reject oversize writes
before commit, including an oversize genesis; do not split or silently skip.
Use the same limits on both ends. Retention has no eviction: at capacity,
stop and explicitly provision another baseline. Cold validation builds a
bounded in-memory model (plus container overhead); a projection can stage the
bounded backlog. No snapshot reader or retained slot waits for an idle peer.
Attempt TTL is five minutes, not a network timeout. Default read lag is zero
and freshness 30 seconds; ordinary reads also check the witness every time.

MXVO/1 is an isolated experimental protocol, **not** a migration of existing
files or transport fields. The 176-byte prefix contains ASCII `MXVO`, version
1, operation, reply flag and status (one byte each), eight 16-byte IDs
(database, origin, partition, incarnation, receiver, source session, target
session, attempt), four little-endian u64 fields (epoch, position, cut,
through), and two little-endian u32 fields (packet limit, body size).
`Hello`, `Prove`, `Admit`, `Deliver`, `Finish` are numbered from zero in order.
Only proof and delivery requests carry a logical envelope. Success echoes
identity and positions with no body; errors contain up to 256 diagnostic
bytes. Reject unknown versions, lengths, old peers and stale responses.
Use the [installed-package example](../examples/sync_24_verified/README.md)
and [Direct regression](../tests/test_sync_verified.cpp) for acceptance.
Global raw, logical-aware snapshot and Selective recovery remain separate;
**none** is an autonomous MXVO fallback. For a damaged partition, restore only
that partition to a different target from its own complete retained history.

## Deferred Table Work

These table families intentionally emit no `ChangeOp` in v0.1:

- `AnyValueTable`, until a wire-level type tag and compatibility policy is
  specified.
- raw `KeyMultiValueTable` capture, direct bulk/range table calls, and general
  multi-writer destructive convergence. The explicit unordered logical adapter
  schema v1 covers insert, typed batch `append()`, key erase, all-matching-value
  erase, and clear; schema v2 additionally covers exact-one erase and typed
  `reconcile()`. Schema v3 adds bounded typed range erasure under the same
  one-writer or causally serialized update contract; capture expands the
  selected keys into existing `EraseKey` logical changes before local mutation.
- `KeyOrderedMultiValueTable` raw capture, baseline import, multi-origin
  histories, and tombstone compaction. Schema v1 remains append-only. Schema
  v2 supports logical `AppendElement` and exact `EraseElement` by persistent
  element id, bounded `erase_at`, key/value erase, clear, and single-origin
  `replace_with()` capture through one authoritative ordered origin.
- `HashedKeyValueStore`, until the relationship between logical key bytes,
  physical storage keys, and hash-index entries is specified.

Do not add `record_op()` calls to these tables until their wire format and
round-trip tests exist. A partial capture path is worse than no capture because
it can make replication appear successful while logical state diverges.

The raw `handle_push()` transport path remains separate from explicit logical
delivery. The logical core uses the following contracts:

- `_mdbxc_sync_schema` is a persistent compatibility marker, not an apply path.
- `LogicalChange` payloads are opaque and are not serialized by the current
  `ChangeBatchCodec`.
- `LogicalTableRegistry` defines the two-phase preflight/apply contract,
  including full schema tuple validation before adapter callbacks.
- `SyncEngine::apply_logical_changes()` owns the MDBX write transaction around
  explicit logical apply and aborts it if an adapter reports failure or throws
  after any mutation. The transport `handle_push()` path still applies raw DBI
  operations only.
- `KeyValueTableLogicalAdapter` and `KeyTableLogicalAdapter` are explicit
  apply helpers with opt-in typed capture sessions. Their `commit_to_outbox()`
  paths can be dispatched by a worker with `enable_logical_delivery`; direct
  logical frames remain caller-delivered and never enter raw pull/push messages.
- `VectorStoreLogicalAdapter` is an explicit schema-v1 apply helper with an
  opt-in typed capture session. It carries explicit record ids and applies
  add, erase, and clear atomically across the four collection DBIs. Erase
  retains the ids marker as allocation high-water, while clear resets every
  DBI; incoming adds validate their embedding dimension before mutation.
  `commit_to_outbox()` can publish its logical frame atomically, and writers
  must still serialize conflicting updates.
- `KeyMultiValueTableLogicalAdapter` follows the same explicit logical-frame
  path. Schema v1 provides unordered insert, version-neutral batch `append()`,
  key erase, all-matching-value erase, and clear; schema v2 adds exact-one
  erase and typed `reconcile()`; schema v3 adds bounded typed `erase_range()`
  capture expanded into exact `EraseKey` changes.
  It does not enable raw `ChangeOp` capture for the table wrapper.
- `KeyOrderedMultiValueTableLogicalAdapter` applies schema-v1 append-only
  changes only through ordered delivery for one origin stream.
  `KeyOrderedMultiValueTableDestructiveLogicalAdapter` applies schema-v2
  `AppendElement` and exact `EraseElement` changes with persistent element
  identity and tombstones; its typed capture session atomically commits local
  mutations and an ordered outbox envelope. Bounded `erase_at`, key/value
  erase, and clear capture resolve canonical logical-codec selectors to exact
  ids with separate candidate and inspected-record bounds. The default resolver
  performs full reverse validation; an opt-in transaction-bound proof from
  `validate_key_index()` uses a non-reusable session lifetime token and applies
  `max_selected_elements` to the complete materialized ID set. Trusted selector
  calls can reuse that validated set without repeating the reverse scan, using
  a separate budget; stale or foreign proofs fail closed. Typed bounded
  `replace_with()` is implemented for single-authoritative-origin schema v2;
  baseline import and other broad state-construction protocols remain deferred.
  Transferring the authoritative origin is an
  application-coordinated schema-marker cutover; it is not automatic failover
  and requires old-outbox drain plus replay-marker retention through the chosen
  retry horizon.
- Logical delivery replay markers can be pruned through a persisted per-origin
  watermark. The watermark DBI is created lazily on the first pruning call, so
  deployments that use pruning must reserve one additional named-DBI slot in
  `Config::max_dbs`; older layouts without it remain readable with a zero
  watermark. Callers must advance it only after an external retention policy
  rules out later unseen frames at or below the boundary. The engine supplies
  ordered delivery and cumulative acknowledgement, but intentionally does not
  supply gap buffering or a universal replay-retention horizon.

Until a causal context or another conflict model is implemented, future logical
table support should document either one authoritative writer for the affected
logical dataset or application-level serialization of conflicting writes.
General concurrent multi-writer convergence must not be claimed for deferred
tables.

## Suggested Next PRs

- Extend logical-frame capability negotiation only when a new adapter requires
  a compatibility distinction beyond the existing schema marker and adapter
  registry fail-closed checks.
- Extend `KeyMultiValueTable` logical capture only after every added bulk or
  reconcile operation has explicit multiset replay semantics and round-trip
  coverage. Raw capture remains disabled.
- Implement scope-aware partial snapshot continuation only under the
  [selective replication design](sync-selective-replication-design.md). A
  partial manifest cannot bootstrap the global per-origin applied cursor; the
  implementation needs separate scope identity, progress, changelog, retention,
  and membership-cutover semantics.
- Define explicit conflict/CRDT semantics before claiming general concurrent
  multi-writer convergence for `KeyMultiValueTable`.
- Design baseline import and multi-origin histories for schema v2 separately;
  the implemented single-origin `replace_with()` and bounded erasure do not
  imply either capability.
- Evaluate whether any `KeyMultiValueTable` framing ideas carry over to
  `AnyValueTable` and `HashedKeyValueStore`.

## Validation Baseline

Before declaring a sync-facing change ready, run the narrow affected tests in
both C++11 and C++17. For shared sync headers and transport contracts, include:

```text
header_sync_umbrella_test
header_sync_transport_umbrella_test
test_transport_middleware
test_http_transport
test_websocket_transport
test_sync_worker
test_sync_replication
```

For benchmark or backend-provider changes, also run the dedicated benchmark,
installed-package, and backend smoke jobs or their local equivalents.

## Validation evidence

The local corrective matrix covers Linux GCC C++11 and C++17 Debug suites,
installed-package consumption, Release benchmarks, and a manual ASan probe.
The repository CI additionally covers macOS, Windows MinGW64, optional
transport providers, parent MDBX target variants, and the process-supervised
HTTP node fleet. These checks establish the tested raw HTTP process path. They
do not turn selective replication, persisted logical recovery resume, or
general multi-writer convergence into supported release features.
