# Sync Recovery And Full Snapshots

Raw replication normally catches up by replaying retained changelog batches.
A full snapshot is a separate, explicit recovery protocol. It is not the same
as an empty raw cursor and it is not a repair tool for an arbitrary existing
replica.

Read [Sync Replication](sync.md) first. Russian version:
[sync-recovery-RU.md](sync-recovery-RU.md).

## Normal Catch-up

An empty raw cursor asks the source for all *retained* batches from sequence
one. A non-empty cursor asks for batches newer than the receiver's durable
per-origin cursor. Both are ordinary changelog replay.

When the source has pruned a batch needed to continue a receiver cursor, pull
returns `SnapshotRequired` and no partial later history. The receiver must
choose a recovery procedure instead of applying a non-contiguous stream.

## Snapshot Scopes

| Scope | Source selection | Destination result | Cursor effect |
| --- | --- | --- | --- |
| `ManifestOnly` | The caller-configured named-user-DBI manifest. | Replaces only those DBIs. DBIs outside the manifest remain untouched. | Never changes global raw-sync progress. |
| `CompleteUserDatabase` | Every named, non-reserved user DBI seen in one stable source read transaction. | Replaces the complete user-DBI inventory of a fresh receiver. | On the final successful import, writes the immutable source tail to `_mdbxc_applied`. |

`ManifestOnly` is a manual physical replacement tool. It cannot bootstrap the
global raw cursor and is never used by `SyncWorker` as automatic recovery.

`CompleteUserDatabase` is the only worker fallback scope. The destination must
be fresh: it cannot already contain user DBIs outside the exported inventory,
local changelog history, or applied cursor progress. It is not an in-place
repair path for a partially replicated database.

```mermaid
sequenceDiagram
    participant W as SyncWorker on fresh receiver
    participant S as Source SyncEngine
    participant Stage as Receiver staging
    participant DB as Receiver user DBIs

    W->>S: incremental pull
    S-->>W: SnapshotRequired
    W->>S: explicit CompleteUserDatabase request with empty cursor
    S-->>W: stable snapshot page 0 and session id
    W->>Stage: validate and stage every page
    S-->>W: final page
    W->>DB: one final transaction: replace user DBIs and bootstrap cursor
```

The receiver validates every page against immutable page-zero metadata. It
does not mutate user DBIs before the final page.

The source assigns each in-memory snapshot session, including logical-aware
recovery, an opaque 128-bit identifier from the operating system's random
source. If that source is unavailable or fails, snapshot creation fails
without publishing a session. A source restart loses the old sessions; new
sessions use random IDs instead of resetting a counter. ID uniqueness is
probabilistic. A snapshot ID is not a cursor, database ID, or authentication
token.

Snapshot export uses `BCryptGenRandom` on Windows, `getrandom` on Linux, and
`arc4random_buf` on macOS. Linux builds need a C library that exposes
`getrandom`; the running kernel must provide it for export to succeed.

The existing wire fields and staging layout are unchanged. Keep both
`snapshot_id` and continuation unmodified. Custom transport token limits
and page budgets must have room for the new opaque strings; the default
token limit is unchanged. Upgrading a receiver alone does not fix a legacy
exporter that reuses its snapshot IDs.

### Opt-in Persisted Complete-Import Resume

`FullSnapshotImportOptions::persist_complete_staging=true` persists accepted
non-final `CompleteUserDatabase` pages in one lazy reserved staging DBI. After
a **receiver** restart, while the source session is still live, enable the same
option, obtain `SyncEngine::full_snapshot_import_resume()`, and continue with
its unchanged `snapshot_id` and continuation. `SyncWorker` does this
automatically for its opt-in full-snapshot fallback.

The source session still owns its retention lifetime. If the source returns
`SnapshotSessionInvalid`, the worker discards the durable staging session; a
later fallback starts a new snapshot. Applications can explicitly abandon a
session through `discard_full_snapshot_import()`.
Starting a new non-persistent `CompleteUserDatabase` import, or explicitly
disabling persisted staging, also abandons any existing durable session.

The final page applies user DBIs, bootstraps `_mdbxc_applied`, and removes the
staging DBI in one MDBX transaction. Thus an interruption before that commit
leaves no user-DBI mutation, while an interruption after it leaves no resumable
staging. The option consumes one named-DBI slot only while an import is
incomplete. `ManifestOnly` and logical-aware recovery keep their existing
in-memory staging contract in this v1.

### Design: Persisted Logical-Aware Recovery Resume

**Already implemented.** `full_snapshot_import_resume()` reconstructs only
an opted-in raw complete session. Logical recovery can install a fresh
receiver's physical replacement and logical baseline atomically, but its
partial pages are process-local. A source restart can invalidate even a
durable receiver continuation. See `test_engine_resumes_persisted_complete_snapshot_import`,
`test_worker_resumes_persisted_full_snapshot_after_restart` and
`test_engine_recovers_logical_baseline_atomically`. None tests durable
logical resume.

**Proposed isolation.** Selective replication already has immutable
descriptors, designated-writer checks, per-scope history and receiver mode.
A complete raw replacement cannot claim a selective receiver. Logical resume
must likewise reject a selective receiver before staging **and** recheck
at final publication. Never infer scope progress from the global tail or
reuse a logical continuation as a scoped baseline.
`test_selective_engine_delivery_and_receiver_modes` covers raw mode
separation, not this future logical import check. Scoped snapshots and
resume are a [separate design](../guides/sync-selective-replication-design.md).
Neither extension is required for the limited infrastructure candidate.

The next recovery extension is a separate durable protocol for the
`LogicalRecoveryRequest` path. It is a design contract, not an implementation
promise in the current release. A durable staged session must record an
explicit protocol kind (`raw-complete` or `logical-aware`); the receiver must
never infer that kind from the physical pages stored in the staging DBI.

Only the proposed successor treats the current headerless
`_mdbxc_snapshot_import` layout as legacy raw staging. The shipped reader
still resumes that layout. The proposed format does not migrate it or interpret a
missing header as `raw-complete`. A newly constructed engine reports that
legacy state as unsupported for resume; the caller must explicitly discard it
before starting a new recovery session. This is a deliberate fail-closed
compatibility boundary for transient staging, not a user-data migration path.

Raw and logical resume remain separate public contracts. The implementation
will expose a `LogicalRecoveryImportResume` result, rather than widening
`FullSnapshotImportResume`, with at least `available`, `source_node_id`,
`requester_node_id`, `db_id`, `snapshot_id`, `continuation`, and
`next_chunk_index`. The logical continuation is accepted only by
`LogicalRecoveryRequest`; it cannot be passed to the raw snapshot API.

The durable identity is the complete recovery binding: source `NodeId`,
requester/receiver `NodeId`, `DbId`, `snapshot_id`, replacement scope, manifest
version and manifest contents, immutable source tail, next chunk index and
opaque continuation, plus a durable-format/schema version. The accepted page
and the metadata describing the exact next continuation are committed in one
MDBX transaction. User DBIs remain untouched until the final page.

For logical-aware sessions, the final commit also restores the logical baseline:
schema markers, replay markers and pruning watermark, ordered-delivery
frontiers, and the receiver-specific pending source-outbox suffix. Source
outbox entries are never copied into the receiver's local outbox. The baseline
is installed only with the final physical replacement, raw cursor bootstrap,
and staging removal, atomically.

After a process restart, a new engine must reconstruct the same logical session
and continue with the unchanged `snapshot_id` and continuation. It must not
start a new source session unless the durable state is explicitly discarded or
the source reports the session expired/invalid. Cancellation or a transient
transport failure preserves resumable staging; explicit discard and permanent
session invalidation remove it.

Resume is fail-closed for a protocol-kind, source/requester/DB, scope,
manifest, tail, continuation, adapter/schema, or durable-format mismatch; for
corrupt or stale staging; for an already-populated logical receiver; and when
materialization bounds are exceeded. Raw and logical staged sessions cannot be
mixed or silently upgraded.

Discard must not decode the staged pages or baseline. A corrupt header or page
therefore makes resume fail closed while leaving user and logical state
unchanged, but `discard_full_snapshot_import()` still succeeds by dropping the
staging DBI directly. Acceptance coverage must prove that this cleanup permits
a fresh recovery session.

The implementation should keep the one-lazy-staging-DBI budget while a session
is incomplete. If the durable format needs additional records, they must be
bounded and versioned rather than creating an unbounded per-session DBI set.
Acceptance coverage must interrupt after a non-final logical page, restart the
engine, resume the same session, commit the baseline exactly once, and prove
that malformed state, cancellation, duplicate final delivery, and raw/logical
session mixing all fail closed.

## Logical-State Boundary

Raw `CompleteUserDatabase` is raw-sync-only. The source rejects it with
`SnapshotLogicalStateUnsupported` when it finds any persistent logical-sync
state, including:

- a logical schema marker;
- logical replay markers or a pruning watermark;
- an ordered-delivery frontier;
- durable ordered-outbox metadata or an envelope.

A raw copy of adapter-owned user DBIs without that logical delivery state could
not safely continue logical replication. `ManifestOnly` likewise makes no
claim to repair or bootstrap logical state.

## Logical-Aware Fresh Recovery

`SyncWorkerOptions::enable_logical_recovery_fallback` is a separate, disabled
by-default path for a fresh replica after `SnapshotRequired`. It uses the
dedicated `LogicalRecoveryRequest` / `LogicalRecoveryResponse` peer contract;
it does not change raw `PullRequest`, `FullSnapshotChunk`, or the raw complete
snapshot guard.

`DirectSyncPeer`, `HttpSyncPeer`, and `WebSocketSyncPeer` implement the same
separate logical-recovery wire contract. Its request includes both the
requester node and target `DbId`; the source rejects a mismatched database
before materializing a snapshot. HTTP bearer and WebSocket session identity
policies apply their existing per-principal DB access rule to that `DbId`.

The source captures one stable read baseline consisting of:

- the complete non-reserved user-DBI snapshot and raw applied-cursor tail;
- logical schema markers;
- replay markers and pruning watermarks;
- ordered-delivery receiver frontiers;
- the source outbox tail and still-pending envelopes for this requesting
  receiver node.

The pending source suffix is contiguous and ends at that receiver's known tail.
It is not shared with another replica that happens to use the same database
identity.

An ordered logical event has one global identity per database and origin:
`(DbId, origin_node_id, origin_sequence)`. The source does not allocate a new
`origin_sequence` when its v0.1 single receiver route moves. Pending outbox
entries and acknowledgements remain receiver-specific. Therefore, move a route
from receiver B to a fresh receiver C only by first performing logical-aware
recovery from B to C. That imports B's ordered frontiers, so C can accept the
next global event from the source. Sending a later event directly to an
unrecovered C fails closed as an ordered sequence gap.

The receiver requires a matching in-memory adapter for every baseline schema.
It stages all physical pages in memory. On the final page it verifies the
baseline, replaces user DBIs, bootstraps the raw cursor, restores logical
metadata, and creates replay markers for source envelopes that were still
unacknowledged. All of those changes commit in one MDBX transaction. The
receiver does not copy the source outbox as its own local outbox.

This last rule makes a subsequent redelivery of an old pending source envelope
a replay acknowledgement rather than a second mutation; the next source
sequence then applies normally. A malformed baseline, missing adapter, or
non-fresh logical receiver state aborts the final transaction.

The source's materialization bounds cover physical snapshot operations and the
accounted logical-baseline representation: fixed records, dynamic container
elements, and serialized variable payloads. The receiver applies the same
combined bound to its staged physical pages and final baseline before opening
the destination write transaction. This is a structural materialization
accounting limit, not a guaranteed process-heap ceiling: allocator overhead,
container capacities, and temporary copies remain implementation-dependent.
`LogicalRecoveryPeer` accepts cooperative cancellation for a recovery call;
cancellation produces a retryable response and discards the unpublished source
session. `DirectSyncPeer` implements this contract.

## Operator Procedure

1. For a newly provisioned replica, start with an empty raw cursor and use
   ordinary changelog replay while the source retains the required history.
2. If a pull returns `SnapshotRequired`, decide whether the receiver can be
   discarded and recreated as a fresh replica.
3. Configure the source for `CompleteUserDatabase` and enable
   `SyncWorkerOptions::enable_full_snapshot_fallback`, or drive the explicit
   snapshot request from application code.
4. Treat `SnapshotLogicalStateUnsupported` as a change of recovery method, not
   as a retryable transport error. For a fresh receiver and a capable peer, use
   the explicit logical-aware fallback; otherwise use an application-specific
   logical recovery process.
5. Use `ManifestOnly` only when replacing the listed physical DBIs is the
   intended application operation and leaving the global replication cursor
   unchanged is correct.

## Other Errors

| Response | Meaning | Usual action |
| --- | --- | --- |
| `SnapshotRequired` | The requested raw history is no longer retained. | Start an explicit fresh-replica recovery, when applicable. |
| `SnapshotNotConfigured` | The source has no eligible snapshot export configuration. | Configure the intended source scope or use a different recovery process. |
| `SnapshotSessionBusy` | The source reached its bounded active-session capacity. | Retry later. |
| `SnapshotSessionInvalid` | The caller supplied an expired, foreign, or malformed continuation. | Start a new snapshot session. |
| `SnapshotLogicalStateUnsupported` | The source has durable logical-sync state that a raw complete snapshot cannot represent. | Do not retry raw snapshot; use a logical-aware procedure. |

For exact transport retry classification, cancellation, TLS, authentication,
and production deployment boundaries, see
[sync-transport-production.md](../guides/sync-transport-production.md).
