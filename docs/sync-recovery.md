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

An empty successful pull means that this source has no further batches to
send for the request. It does not prove that the receiver has all user data
or that the source has all required origins. Pre-capture writes, omitted
operations and empty DBIs need not appear in the changelog.

When the source has pruned a batch needed to continue a receiver cursor, pull
returns `SnapshotRequired` and no partial later history. The receiver must
choose a recovery procedure instead of applying a non-contiguous stream.

The origin index is not the only evidence of a source position. Keep the
local sequence and per-origin removal markers in `_mdbxc_meta` with the
changelog. Prune or erase only through `ChangeLogStore` and commit the
metadata together with the deletion. Repairing the index does not restore
removed batches. If a legacy index claims a position that cannot be confirmed
independently, rebuilding it or exporting a complete snapshot fails. Do not
clear the index to bypass this check. Recover from an authoritative copy or
qualify a new history separately. Upgrade all writers before pruning; an old
writer does not maintain removal markers.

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

Fallback is opt-in and triggered by `SnapshotRequired`; it is not an automatic
bootstrap on an empty cursor or a successful empty pull. Use an explicit
snapshot request if a fresh receiver needs a baseline that replay cannot supply.
Even a complete physical snapshot does not make an unsupported table family
replicable: subsequent writes still need a supported capture path.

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

The receiver validates every page against immutable page-zero metadata.
For raw and logical-aware recovery, it checks the destination before staging
and again in the final writer. No manifest DBI may already contain data.
Even an empty DBI is unsafe if the receiver has prior replication state:
this includes retained or removed history, applied progress, receiver mode,
selective progress, logical schema, replay markers, watermarks, order,
journal or outbox. The import rejects that state without clearing it.
Use a separate fresh destination. No user DBI changes before the final commit.

The source assigns each in-memory snapshot session, including logical-aware
recovery, an opaque 128-bit identifier from the operating system's random
source. If that source is unavailable or fails, snapshot creation fails
without publishing a session. A source restart loses the old sessions; new
sessions use random IDs instead of resetting a counter. ID uniqueness is
probabilistic. A snapshot ID is not a cursor, database ID, or authentication
token.

Sending the final page does not acknowledge the receiver's final commit.
The source retains the session for retries until idle expiration. Completed
sessions can therefore still occupy slots (default: four sessions, 300
seconds of idle time, expired sessions pruned on snapshot requests).

Snapshot export uses `BCryptGenRandom` on Windows, `getrandom` on Linux, and
`arc4random_buf` on macOS. Linux builds need a C library that exposes
`getrandom`; the running kernel must provide it for export to succeed.

The existing wire fields and staging layout are unchanged. Keep both
`snapshot_id` and continuation unmodified. Custom transport token limits
and page budgets must have room for the new opaque strings; the default
token limit is unchanged. Upgrading a receiver alone does not fix a legacy
exporter that reuses its snapshot IDs.

The source reserves a slot while preparing page zero for raw or logical-aware
recovery. If the engine rejects that page (for example, `BatchTooLarge`), it
releases the slot without issuing a session ID. Correct the cause and start
again. A rejected continuation does not discard an issued session: retry
with the same ID and token while the session is live. A lost successful
response is not a rejection; starting again can consume another slot.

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

## Snapshot-First Raw Replica

For a dedicated, initially fresh follower of one known history, set
`SyncWorkerOptions::bootstrap_raw_source` to the expected nonzero source
`NodeId`. This is independent of fallback. Zero keeps ordinary replay.
Configure `CompleteUserDatabase` on the source; do not enable logical
delivery or recovery. Bind the peer externally to that source and history:
an ordinary incremental response does not authenticate the responder.

The worker loads or resumes a complete baseline before replay, even with no
log or a contiguous log starting at one. A local marker commits with the
baseline and each later apply. Keep this mode and the same source ID after
restart. Old replicas with progress but no marker require a new target.
If retention overtakes the cut, preserve the old target and start again on
another fresh one. An applied-only origin can be included in the baseline;
subsequent updates must actually be available for relay.

`SyncWorkerRoundResult::raw_cut_confirmed` means the committed cursor
matches the known positions advertised by that pull, for every represented
origin, with no pending page. It stays false on ordinary replay, incomplete
pagination or a failed round. It does not certify the data, future lag or
authority. Admit reads only after independent verification. Require fixed
DBIs and compatible raw codecs, supported capture for every later mutation,
one worker and no local writes. Stop on DDL, restore, source switch or
unproven history. A drop/recreate after the cut can be invisible to raw
replay, even under the same name and flags.

## Readiness And Source Changes

The application decides when to serve reads. A worker's running state, a
successful round or a post-commit callback is not that decision. Check that the
expected inventory and baseline are committed and that all required origins
have caught up to known positions for the admitted history. Define the allowed
read lag explicitly. Partial staging is not a readable replica; a local commit
is not a remote read-after-write guarantee.

Ordinary raw apply does not append another node's applied batches to the
receiver's local changelog. Promoting a receiver can therefore expose its new
local batches without the older remote history another receiver still needs.
A restored copy can also diverge while retaining the same node and database
IDs. Matching IDs, sequence numbers, or the last observed batch do not prove a
common prefix. `SnapshotRequired` covers known retention gaps; it is not a
general detector for these situations.

On an unproven source switch or rewind, stop replay and do not claim readiness
for the new history. Fence the old writer before accepting writes on its
replacement. Preserve the existing replica and its cursor; do not lower or
reset the cursor to make replay fit. When continuity cannot be established,
build and validate a separate fresh replica from the chosen authority before
switching reads. A live replica is not a backup of data before an erroneous
write or delete.

## Operator Procedure

1. For a newly provisioned replica, use empty-cursor replay only when its
   provisioned DBIs and known retained history are enough for the intended
   profile. Otherwise acquire an explicit baseline on a fresh target.
2. If a pull returns `SnapshotRequired` for an existing replica, plan a separate
   fresh target rather than trying to repair that replica in place.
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

## When Replication Stops At A Large Commit

A failed round can have durable progress. If a small batch is followed by a
batch over the hard limit, a single pull can fail before returning either.
With `max_batches = 1` and page draining, the first page can already be
committed when the second fails. Inspect `batches_applied`, `sync_error_code`,
the transport diagnostic and the durable applied cursor for each origin.
Do not reset progress or split a captured transaction at the receiver.

- `max_bytes` is a soft page target, not a way to increase
  `max_single_batch_bytes`. Account for the encoded operations, not only
  the application's value bytes.
- Budget for all batches in a reply, framing, origin cursors, encoder and
  decoder bounds, and the actual HTTP or binary channel limits. One
  successful transport response can contain a negative protocol result.
- Track the last advancement time per admitted origin and compare it with a
  known source position. On a stall, correlate the sequence and encoded size
  with the source changelog. The error text is not a structured origin ID;
  an ambiguous multi-origin response needs source-side diagnostics.
- On `BatchTooLarge`, automatic snapshot fallback does not bypass the limit.
  Adjust the entire profile within measured resource limits and retry from
  durable progress, or prepare a verified separate baseline with a retained
  tail. Check the snapshot materialization and import bounds independently.

For raw and logical-aware snapshots the hard limit applies to the whole
encoded physical chunk, including manifest, cursor and continuation, not
the transport envelope. Count one `ClearTable` per DBI plus one `Put` per
row, including duplicates. A page at the default 10,000-operation bound
continues on another page. Each value still has to fit the 4 MiB default;
one operation cannot be split. A logical final baseline and transport
framing need their own headroom. Align both endpoints and the channel.

An ordinary captured commit may exceed the endpoint's codec profile even
after a successful local commit. HTTP and WebSocket servers return an
incremental `BatchTooLarge` without any batches if the error itself fits.
Isolate with `max_batches=1`, adjust compatible limits on both sides, or
use a separately validated complete baseline. Do not retry unchanged
indefinitely. Direct peers do not pass through the transport codec.
Set `SyncWorkerOptions::permanent_failure_policy` to
`SyncWorkerPermanentFailurePolicy::StopWorker` to stop the background loop
in `Failed` on a non-retryable `BatchTooLarge`, even over HTTP 200. The
default `KeepRetrying` backs off and retries.

### Empty Nodes And Admission

Limit concurrent starts. A first request repeated without a continuation
can occupy another slot even for the same requester. Keep a bounded queue
with backoff and an explicit attempt identity in the application. Do not
discard completed sessions solely because the last reply was sent: a
receiver may need to replay that continuation. Discarding receiver staging
does not release a source slot.

Keep new targets out of service until the committed rows, empty tables and
per-origin positions have been verified. A crash between the final commit
and publication leaves a nonempty target, not permission to bootstrap it
again. Verify its provenance or quarantine it. To serve a read after a write,
wait for the required position on the same history or route to the writer.

## Other Errors

| Response | Meaning | Usual action |
| --- | --- | --- |
| `SnapshotRequired` | The requested raw history is no longer retained. | Start an explicit fresh-replica recovery, when applicable. |
| `SnapshotNotConfigured` | The source has no eligible snapshot export configuration. | Configure the intended source scope or use a different recovery process. |
| `SnapshotSessionBusy` | Source session capacity is exhausted or a new ID collided with an active session. | Retry later with backoff. |
| `SnapshotSessionInvalid` | The caller supplied an expired, foreign, or malformed continuation. | Start a new snapshot session. |
| `SnapshotLogicalStateUnsupported` | The source has durable logical-sync state that a raw complete snapshot cannot represent. | Do not retry raw snapshot; use a logical-aware procedure. |

For exact transport retry classification, cancellation, TLS, authentication,
and production deployment boundaries, see
[sync-transport-production.md](../guides/sync-transport-production.md).
