# Sync Table Coverage Matrix

This document is the source-of-truth matrix for sync v0.1 table coverage. It
describes which public table wrappers emit `ChangeOp` records when a
`ThreadLocalChangeAccumulator` is attached to the writing `Connection`, and
which wrappers intentionally stay outside raw capture until their wire format
and round-trip semantics are defined.

The Sync v0.1 transport path replicates raw physical DBI operations. It does
not deserialize table values during transport, and remote apply replays the
captured physical `storage_key` / `value` bytes through
`SyncEngine::handle_push()`. Explicit logical adapters have their own ordered
delivery protocol and durable outbox; `SyncWorkerOptions::enable_logical_delivery`
can dispatch that outbox through a logical-capable peer after a raw round drains.

## Matrix

| Table wrapper | v0.1 status | Captured operations | Apply semantics | Main tests |
| --- | --- | --- | --- | --- |
| `KeyValueTable<K, V>` | Supported | `Put`, `Delete`, `ClearTable`; point writes, bulk writes, range erase, and clear paths are implemented. | Raw key/value bytes are replayed into a destination DBI opened with captured DBI flags. | `test_sync_capture`, `test_sync_replication`, `test_sync_engine` |
| `VersionedKeyValueTable<K, V>` | Narrow LWW v1 adapter | Only point `insert_or_assign` and `erase`, each with a non-empty application source version. | Durably registers its DBI; with `ConflictPolicy::LastWriterWins`, source-version bytes order competing operations and equal versions use origin `NodeId`. Tombstones prevent stale puts from resurrecting deletes. | `test_sync_engine` |
| `KeyTable<K>` | Supported | `Put`, `Delete`, `ClearTable`; insert, erase, range erase, and clear paths are implemented. | Raw key bytes are replayed with empty values. | `test_sync_capture`, `test_sync_engine`, `test_sync_replication` |
| `ValueTable<V>` | Supported | `Put`, `Delete`, `ClearTable`; set, insert, update, erase, and clear paths are implemented. | The singleton physical key and serialized value bytes are replayed. | `test_sync_capture`, `test_sync_replication` |
| `SequenceTable<V>` | Supported | `Put`, `Delete`, `ClearTable`; append, `insert_or_assign`, erase, and clear paths are implemented. | Stable `uint64_t` sequence keys and value bytes are replayed. | `test_sync_capture`, `test_sync_replication` |
| `MetadataTable` | Supported | `Put`, `Delete`; every typed setter, `set_schema_version()`, and `erase()` are captured. | String keys and tagged value bytes are replayed into one DBI. Typed getters preserve their fail-closed type and payload validation after apply. | `test_sync_capture`, `test_sync_replication` |
| `VectorStore` | Raw plus limited logical adapter | Raw capture flows through its internal `SequenceTable` and `KeyValueTable` members. The schema-v1 `VectorStoreLogicalAdapter` explicitly captures and applies add, erase, and clear across ids, embeddings, text, and metadata with explicit record ids. Erase retains the ids marker as allocation high-water; clear resets all four DBIs. | Raw apply replays physical member-table operations; logical apply validates the adapter marker, record state, and embedding dimension before mutation. `commit_to_outbox()` can publish the logical frame atomically and the worker can deliver it through a capable peer. Both paths require one authoritative or externally serialized writer per collection. The logical adapter is opt-in, not a generic multi-DBI primitive or distributed conflict resolver. | `test_sync_capture`, `test_sync_replication`, `test_vector_store_logical_adapter` |
| `AnyValueTable<K>` | Deferred | No `ChangeOp` in v0.1. | Not applied by sync as a typed heterogeneous table. | `test_sync_capture` negative coverage |
| `KeyMultiValueTable<K, V>` | Schema-v3 logical adapter plus automatic capture | No raw `ChangeOp` in v0.1. | `SyncEngine::bind_key_multi_value_logical_capture()` durably binds the DBI to a receiver-neutral logical dataset. Ordinary supported API calls atomically add schema-v3 frames to `LogicalJournalStore`; routing later materializes each receiver route. Missing runtime binding, public raw-capture suppression, legacy typed capture sessions, and caller-created writable raw transactions fail closed. The normal unbounded `erase_range()` remains unsupported for a bound DBI; general multi-writer destructive convergence remains deferred. | `test_key_value_logical_adapter`, `test_sync_capture` negative coverage |
| `KeyOrderedMultiValueTable<K, V>` | Schema-v1 automatic append capture plus limited ordered adapters | No raw `ChangeOp` in v0.1. `SyncEngine::bind_key_ordered_multi_value_logical_capture()` binds schema v1 to a receiver-neutral logical journal; schema v2 captures `AppendElement` and exact `EraseElement` by persistent id. | Both schemas require one authoritative ordered origin and fail closed for direct logical frames or unordered delivery. A schema-v1 automatic binding journals ordinary `append`/`insert` calls, including batch append, and deliberately rejects destructive table calls; receivers are selected later through journal materialization. Schema v2 persists element identity and tombstones, and its typed capture atomically commits local mutations plus an ordered outbox envelope. Bounded `erase_at`, key/value erase, and clear resolve selectors to exact ids before mutation; `replace_with()` is also implemented for single-origin schema-v2 capture. The default resolver performs full reverse validation, while an opt-in transaction-bound proof uses a non-reusable session token, bounds its complete materialized ID set, and can reuse that validated set for trusted selector calls with a separate budget. Baseline import, multi-origin histories, and tombstone pruning/compaction remain separately deferred. | `test_key_value_logical_adapter`, `test_key_ordered_multi_value_destructive_state`, `test_key_ordered_multi_value_destructive_adapter` |
| `HashedKeyValueStore<K, V, H, Layout>` | Deferred | No `ChangeOp` in v0.1. | Hash-index identity and logical-key mapping are deferred. | `test_sync_capture` negative coverage |

## Atomic setup and raw replication

For `KeyValueTable::create_only`, the caller's commit publishes new DBI
names and seed rows together **locally**. With raw capture attached:

- Each seed contributes a `Put` to that writer's batch. Rollback publishes
  nothing. Creating only empty DBIs emits no batch and consumes no origin
  sequence number.
- Incremental apply can create a DBI for a captured operation with its
  physical flags. A schema-version row can therefore arrive **without**
  required empty DBIs. Provision these locally or bootstrap a fresh replica
  with [`CompleteUserDatabase`](../docs/sync-recovery.md), whose inventory
  includes empty named user DBIs and their flags.
- Before serving requests, verify required names, flags, codecs and schema
  together. A marker alone is not proof of readiness. Raw sync does not
  install custom comparators, replay drop/recreate or run migrations.
  `ClearTable` removes rows, not the DBI.
- Neither path copies the source's `TableSequence` counter. This DBI-local
  allocator is distinct from replicated `SequenceTable` records and the
  origin's batch sequence. Account for existing IDs before allocating on a
  restored node.

`test_sync_table_bindings` compares incremental and complete imports of
the same setup. If managed sync binds a table before its first typed open, see
“Atomic setup and strict reopen” in the [table API guide](table-api-guide.md).

## Supported Capture Contract

Recreate the capture scope, accumulator, tables and adapters after reconnect.
`VersionedKeyValueTable` rejects a retired table even when its DBI name already
has a durable versioned registry entry in the reopened environment.

Within a raw batch, deleting the last key or clearing a DBI does not drop
it. Keep the preflighted handle for the following operations. Reopening the
empty table with creation flags can silently change the key order for a
legacy sender that omitted `MDBX_INTEGERKEY`. The `test_sync_engine` cases
`test_engine_legacy_delete_put` and `test_engine_legacy_clear_put` check
the stored flags, data, cursor and replay after reopening the environment.
This rule preserves an existing order; it cannot infer a missing schema.

Raw replay preserves bytes, not necessarily logical keys. Prerequisites
include compatible codecs and value domains on both peers. See the
[numeric key matrix and replay fixtures](numeric-key-compatibility.md).

The experimental checked map profile (see “Checked map setup” in the
[table API guide](table-api-guide.md))
does not admit Sync. This includes direct logical map preflight, apply,
capture sessions and suppression scopes, even without an engine. Do not
fall back to raw handles or unchecked open. See `storage_catalog_test`.

For comparison-equal keys, ordinary `KeyValueTable` upserts and deletes
capture the existing **physical** key, not another spelling. `KeyTable`
deletes use the same rule. Any-value, metadata and multi-value writes
also reuse the stored representative. Versioned mutations reject a
different spelling of an existing key; logical capture needs canonical
identities supplied by the application. A raw receiver finding different bytes for an
equal key rejects the put or delete; global apply reports
`PhysicalKeyMismatch`. Roll back the entire writer on conflict: detection
can depend on earlier operations and leaves the writer abort-only. An ACK
cannot prove equivalent comparators: provision identical ordering on both
peers before access, including after reopen. Do not mix historical batches
with inconsistent representatives. Versioned identities require one
canonical byte string even after deletion (tombstones); custom equivalence
is not a versioned identity policy. See `equivalent_key_test`.

For supported wrappers, application CRUD code does not need per-method sync
calls. Attach capture to the writing connection, preferably through
`SyncCaptureScope`, then use the normal table API:

- a standalone captured write becomes one local sync batch;
- captured writes spanning several supported tables in one explicit caller
  transaction become one atomic local sync batch;
- reads, scans, vector search, and other non-mutating APIs are not captured;
- remote apply commits one pulled page in one destination MDBX transaction.

The captured DBI name, DBI flags, physical key bytes, and value bytes must
remain sufficient to open or validate the destination DBI and replay the
operation without table-specific decoding.

After a supported native write, failure to prepare, validate, forward or
flush its required capture prevents a managed transaction from committing.
Retrying commit cannot bypass the failure or flush again. Roll back or let
the guard abort. A failed operation **before** mutation (including staging
a mapped key before cursor deletion) does not by itself invalidate earlier
successfully captured writes. This is a per-mutation guarantee, not a
savepoint around an arbitrary bulk call.

`test_key_value_capture_preparation` and `test_table_capture_failures`
exercise these boundaries with real transactions, an attached accumulator,
allocation faults and failures after recording or flushing. They check
durable user data and capture state after reopen.

| Family | Faults and controls |
| --- | --- |
| `KeyValueTable`, `KeyTable` | Point put/delete, bulk, reconcile, range staging vs. post-delete copy, clear. |
| `ValueTable` | Throwing updater before write; set, insert, update, erase and clear. |
| `SequenceTable` | Overflow before append; append, append-many, set, erase and clear. |
| `MetadataTable` | Tagged encoding before write vs. copying the tagged value afterwards; erase. |
| Raw `VectorStore`, versioned points | Owning transactions abort on failure. No caller commit to retry. Check all collection DBIs or revision/tombstone state and raw log. |
| Typed logical sessions | Rollback, frame copy, outbox rejection after enqueue, pre-commit failure, inactive retry and a fresh successful delivery. Check the output-vector path where supported. Vector ids are suppressed from raw capture together with the other three DBIs. |
| Automatic logical capture | Partial duplicate removal, binding/codec errors after mutation, raw and later journal flush failures, discard under memory pressure, and rejected unsupported operations. |

`test_writer_capture_handoff` pauses discard after a simulated terminal
commit or rollback failure while another thread acquires the native writer. With sync
enabled, the connection delays binding that writer until raw and logical
discard finish, even if MDBX reuses the handle address. Discard must not
re-enter the transaction or start or wait for a writer. After reopen the
test checks the data, decoded raw batches and logical journal tail.

For a managed writer, `SyncCaptureSuppressionScope` expires at guard
destruction or transaction completion, whichever comes first. The same
lifetime applies to internal logical-apply suppression. A late destructor
cannot remove a nested scope of the next writer. The connection must
outlive guards. An unmanaged handle has no completion hook: end its scope
before ending the native transaction. This does not enable unmanaged
writes under capture. The handoff test reopens the data and verifies the
exact batch after commit, rollback, guard abandonment and terminal error.

These are representative failure points, not proof against arbitrary
allocator, filesystem or process failures. Deferred tables remain local-only.

`VersionedKeyValueTable` is deliberately outside that general raw contract. It
owns one automatic write transaction per point operation, suppresses ordinary
capture for the table mutation, and emits one revisioned raw `ChangeOp`. It
requires initialized sync identity and an attached `ThreadLocalChangeAccumulator`.
The adapter durably registers its DBI in `_mdbxc_versioned_dbis`. Registered
DBIs accept only these revisioned `Put`/`Delete` operations; `ClearTable`,
ranges, bulk operations, direct raw writes, and generic logical-table writes
fail closed. The durable `Connection` lookup remains active without a live
`SyncEngine` and is not bypassed by capture suppression. Other table DBIs
continue under their ordinary raw contracts on the same LWW engine. Full
snapshots may not include a registered DBI. The registry and
`_mdbxc_identity_index` consume two additional named DBIs; the index retains
delete tombstones.

Logical table sync is still a reserved extension. The scaffolding added for it
has three separate pieces that must not be treated as support by themselves:

- `_mdbxc_sync_schema` records an explicit application schema id, logical kind,
  schema version, and owned DBI names. Owned DBI names are treated as a
  canonical sorted unique set;
- `LogicalChange` describes an opaque adapter-owned payload;
- `LogicalTableRegistry` reserves a two-phase preflight/apply path and validates
  the full schema tuple plus reserved flags before invoking adapters.

`KeyValueTableLogicalAdapter`, `KeyTableLogicalAdapter`, and
`VectorStoreLogicalAdapter` are explicit logical apply helpers with opt-in
typed capture sessions. Their `commit_to_outbox()` paths atomically publish a
logical envelope; a worker with `enable_logical_delivery` sends that envelope
through the separate capability-gated logical peer protocol. Direct logical
frames remain caller-delivered and are not placed in raw pull/push messages.

Until a wrapper has a codec extension, a registered adapter, capture tests, and
round-trip tests, it must remain in the deferred rows below and must not emit
logical or raw `ChangeOp` records.

Focused capture and round-trip tests currently cover representative write,
delete, bulk, range-erase, wrapper-specific `ClearTable`, indirect
`VectorStore`, and deferred-table negative paths.

## VectorStore Sync Boundary

`VectorStore` participates through raw replication of its four internal DBIs:
ids, embeddings, text, and metadata. The opt-in schema-v1
`VectorStoreLogicalAdapter` provides a separate logical contract for add, erase,
and clear, with explicit ids and a four-DBI preflight. Both paths support a
leader/follower topology or an application that serializes writers externally.
Neither provides a distributed id allocator or cross-node conflict resolution;
the logical adapter is an application-owned schema rather than a generic
multi-DBI primitive.

For a collection with an existing logical schema marker, reopen through
`VectorStoreLogicalAdapter::open_store_for_schema()`. It opens all four DBIs
without `MDBX_CREATE`, so missing or incompatible storage fails closed; direct
`VectorStore` construction remains create-by-default for non-schema use.

Replicas must use the same collection name and compatible embedding
serialization. The vector metric is local query configuration rather than
logical schema state; applications that require identical search ranking must
configure every replica with the same metric. A remote apply invalidates an
already-open store's RAM index through the connection generation and it rebuilds
lazily before the next index-dependent operation. A failed RAM rebuild during
logical rollback also leaves the index stale: search must first rebuild it
from durable rows rather than use rolled-back ids. The logical adapter remains
opt-in and does not relax the writer-serialization requirement.

## Deferred Table Rules

Do not add `record_op()` calls to deferred wrappers until the same PR also
defines:

- a persistent logical schema id and `SchemaRegistryStore` record, when the
  wrapper needs table-specific logical apply;
- the wire representation, including any table-specific metadata;
- the `ILogicalTableAdapter` implementation and preflight/apply rules;
- apply-side reconstruction or validation rules;
- a transaction owner that aborts the whole apply transaction if an adapter
  reports failure or throws after any mutation;
- capture tests for every mutating method that can change logical state;
- round-trip replication tests that compare source and destination logical
  state;
- negative tests for unsupported conflict or ordering scenarios.

A partial capture path is worse than no capture: it can make replication appear
successful while source and destination table semantics diverge.

## Deferred Designs

`KeyMultiValueTable<K, V>` has a limited explicit logical adapter for the
unordered multiset model. Repeated identical `(key, value)` pairs preserve
multiplicity under single-writer or causally serialized updates. Raw v0.1
capture, direct bulk/range table calls, and general concurrent destructive
updates remain deferred. The typed session supports batch `append()` in all
supported schema versions, schema-v2 `reconcile()`, and schema-v3 bounded
`erase_range()` capture.
The adapter rejects truncated pair payloads, oversized declared lengths,
trailing bytes, payload-bearing clear, and unknown opcodes before mutation.
The detailed typed contract and its remaining deferred boundaries live in
`include/mdbx_containers/sync/DESIGN.md`. Typed capture is enabled for the
documented schema-v1/v2/v3 operations; raw capture, direct bulk/range table
calls, and general multi-writer destructive convergence remain deferred.

`KeyOrderedMultiValueTable<K, V>` has two ordered logical schemas. Schema v1 is
append-only and can be durably bound to receiver-neutral automatic journal
capture through `SyncEngine::bind_key_ordered_multi_value_logical_capture()`.
The binding records the logical dataset destination, never a receiver route;
ordinary `append`/`insert` calls (including batch append) publish schema-v1
frames atomically, while destructive table calls fail closed. Schema v2 adds
`AppendElement` and exact `EraseElement` by a
persistent `OrderedElementId`, with Live/Tombstone state, per-origin introduced
high-water integrity, and typed capture that atomically commits the mutation and
an ordered outbox envelope. Both require one authoritative ordered origin.
Moving a bound v1 DBI to schema v2 requires a separate migration of existing
occurrences, auxiliary state, the durable binding, and delivery/journal state;
it is not a schema-marker version update.
Bounded `erase_at`, key/value erase, and clear expand a complete
canonical-codec selector result into deterministic exact-id operations before
mutation. Candidate-expansion and inspected-record budgets apply to the entire
operation, including remaining mutation-time reads. Single-origin
`replace_with()` is implemented; baseline import, multi-origin histories,
tombstone pruning, and compaction remain deferred. The
transaction wrapper's native
commit-error cleanup path has deterministic test-only coverage after ordered
capture preparation: the injected path aborts the native handle before
returning an MDBX error, notifies the attached capture sink of the discard, and
requires the physical table, state, and outbox to all roll back. This is not a
claim of real storage-I/O fault injection.

`AnyValueTable<K>` needs value type-tag propagation or another explicit
compatibility policy. The current sync wire operation only carries raw value
bytes and cannot express which logical type was written.

`HashedKeyValueStore<K, V, H, Layout>` needs a logical-key identity model that
accounts for both its public key bytes and its internal hash-index storage.
Replicating only one side of the store would corrupt lookup semantics.

## Validation Baseline

When changing sync-facing table capture, run focused C++11 and C++17 tests:

```text
test_sync_capture
test_sync_table_bindings
test_transaction_table_capture
test_key_value_capture_preparation
test_sync_replication
test_sync_engine
test_sync_randomized
```

For transport or worker changes that move captured batches between nodes, add:

```text
test_http_transport
test_websocket_transport
test_sync_worker
```

For broad table serialization changes, also include the table wrapper tests
that exercise the affected key/value type.
