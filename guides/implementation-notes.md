# Implementation Notes

## Header-Only Layout

The public include root is `include/`. The umbrella header is
`include/mdbx_containers.hpp`; individual public headers live under
`include/mdbx_containers/`.

The CMake target is `mdbx_containers`. It is always an `INTERFACE` target that
exports include paths, C++11 requirements, and the MDBX dependency to consumers.
The project intentionally does not build a static archive because the public API
is header-only and template-heavy.

## Transactions

- `Connection` owns the MDBX environment and privately inherits
  `TransactionTracker`.
- `Transaction` is an RAII guard around `MDBX_txn`.
- A borrowed reader can retain `auto id = txn.activation_id();` and check
  `txn.is_active(id)` **before** using state cached for that activation.
  Pair it with `connection.owns_active_transaction(txn)` and the required
  `txn.mode()`. The former checks this connection's tracker, calling thread
  and usable native state. `txn.is_active_on_this_thread()` alone does not
  check the expected connection. Neither probe extends lifetime or allows
  concurrent use. `txn.snapshot_id()` returns the native transaction number
  (zero if unusable here), not a guard or environment identity. A non-null
  handle is not proof: read reset retains the handle and renew can even
  return the same snapshot number. Closing a guard does not extend the
  lifetime of anything borrowed from it.
- Successful begin (including renew) publishes a fresh nonzero ID. Repeated
  begin on an active guard does nothing. Failed registration/renew publishes
  none. Move transfers the ID and leaves the source inactive. Reset, abort,
  commit and terminal native commit or abort errors invalidate it. A non-consuming
  failure (e.g. precommit rejection or thread mismatch) preserves it.
  The inactive/default ID never passes `is_active`.
- IDs are local to one linked copy of this header-only implementation;
  neither compare across dynamic modules/processes nor persist them. They
  are not synchronization identities, authorization tokens, snapshot versions
  or writer fences. Never drive the transaction lifecycle through the raw
  handle: native reset/renew/termination bypasses wrapper tracking. Recompile
  consumers together when changing the guard layout.
- For ordinary table overloads use `BaseTable::checked_read_txn` or
  `checked_write_txn` **before** forwarding to an optional raw-handle API.
  Both share `checked_managed_txn` with `TableSequence`. A completed writer's
  null handle would otherwise select automatic or thread-bound work, and
  a reset reader can still have a handle. Preserve the raw path's separate
  environment and sync checks. The bounded API has its own status-based
  admission. See `tests/explicit_transaction_test.cpp`.
- Automatic table operations create transactions internally.
- Manual transactions are available through `Connection::begin()`,
  `Connection::commit()`, and `Connection::rollback()`.
- Nested MDBX transactions are not supported by default project behavior.
- mdbx-containers uses the default MDBX transaction ownership model and does
  not enable `MDBX_NOSTICKYTHREADS`.
- Use one shared `Connection` for one MDBX environment/database, and keep at
  most one active transaction per thread.
- Do not pass `Transaction`, raw `MDBX_txn*`, or MDBX cursors across threads.
  Commit, roll back, abort, reset, and destroy transaction guards on the owning
  thread.
- Any caller-supplied `MDBX_txn*` or `Transaction` passed to a table wrapper,
  `SyncEngine`, sync store, or capture accumulator must belong to the same
  MDBX environment as that object. Foreign-environment handles are rejected
  with `std::invalid_argument` before DBI handles are used.
- Treat `Connection::configure()`, `connect()`, `disconnect()`, `cleanup()`, and
  destruction as lifecycle-only operations. They must not race with table
  operations, active transactions, or MDBX cursors.
- `Connection::shutdown()` is the coordinated close API. It requests shutdown,
  rejects new transactions, waits until `TransactionTracker` has no open
  transaction handles, then calls `disconnect()`.
- `Connection::shutdown_for(timeout)` has the same shutdown request semantics
  but returns `false` on timeout. The shutdown request remains active, so new
  transactions stay rejected and callers may retry after workers finish.
- `Connection::disconnect()` is strict: close only when no transaction handles
  remain. It must not abort/reset transactions owned by another thread; return
  a clear `MDBX_BUSY` failure instead.
- Per `mdbx_env_close_ex()`, only `MDBX_BUSY` retains the environment.
  Even a final flush error retires the connection-local generation before
  the error is reported. The generation is not a DBI number, comparator
  proof or transaction activation. Checking it requires no DBI reopen or
  new mutex on a table operation. It does not synchronize concurrent reconnect.
- A completed managed writer has no live handle. Its next `begin()` must
  check the generation and reserve a slot under the same lifecycle lock as
  `Connection::transaction()` before calling MDBX. A reset reader keeps its
  reservation. The owning connection must outlive all uses of its guards.
- Do not call `shutdown()`/`shutdown_for()` from a thread that currently owns an
  active or reset transaction handle; that would wait on itself.
- `Connection::m_mdbx_mutex` protects connection lifecycle/config state and the
  manual transaction map. It is not a global MDBX operation lock, and
  `Connection::transaction()` uses it only to gate new transactions against
  shutdown/disconnect races.
- `TransactionTracker::m_mutex` protects only the thread-id-to-`MDBX_txn*`
  registry and its condition variable. It does not make transaction handles
  cross-thread safe.
- Be careful with current-thread transaction lookup when modifying
  `TransactionTracker`, `Connection`, `Transaction`, or `BaseTable`.

Close-path examples:

```cpp
// Clean lifecycle: no open transaction handles or cursors remain.
conn->disconnect();

// Coordinated application stop.
stop_requested.store(true);
conn->shutdown();
worker.join();

// Bounded service stop; shutdown remains requested after false.
if (!conn->shutdown_for(std::chrono::seconds(2))) {
    request_worker_stop();
    worker.join();
    conn->shutdown();
}
```

MDBX references:

- `mdbx_txn_begin()` documents that a transaction and its cursors must only be
  used by a single thread, and that a thread may only have one transaction at a
  time unless `MDBX_NOSTICKYTHREADS` is used:
  https://libmdbx.dqdkfa.ru/group__c__transactions.html
- `mdbx_env_close_ex()` documents that only one thread may close the
  environment and that all transactions, tables, and cursors must already be
  closed before the environment is closed:
  https://libmdbx.dqdkfa.ru/group__c__opening.html

## Serialization

Serialization helpers live in `include/mdbx_containers/detail/utils.hpp`.

Important invariant:

- Do not reintroduce `thread_local` STL containers as serialization scratch
  buffers. Windows/MinGW can crash at thread shutdown because thread-local STL
  destructors may run after the relevant runtime heap state has changed.

Use `SerializeScratch` for temporary serialized data:

```cpp
struct SerializeScratch {
    alignas(8) unsigned char small[16];
    std::vector<uint8_t> bytes;
};
```

The inline `small` buffer is used for small fixed-size values. `bytes` is used
for larger or variable-size serialized data and is owned by the calling scope.
An `MDBX_val` returned from a serialization call is valid only while the
associated scratch storage remains unchanged.

## Named Tables

Use `Connection::inspect_table(name, txn, expected_flags)` to check an
application DBI *without* opening, rebinding, creating or closing a named
handle. Pass an active guard on the owning thread. There is no implicit
transaction, including on writable connections. The catalog scan stops at
the exact table name; it can traverse the whole catalog for a missing name.
This is a setup/diagnostic operation, not a hot-path lookup. Unnamed
application rows do not count as named tables.

Persistent flags must match exactly, including for empty tables. Statistics
apply only to `TableStatus::FlagsMatch`. This status does **not** prove
key or data comparator identity: an already-bound table can have a custom
comparator and still use default flags. Do not treat flag equality or sample
comparisons as proof of bytewise ordering. A failed explicit comparator
open can invalidate an existing environment-level handle on libmdbx 0.14,
so inspection does not attempt one. Missing, flags mismatch, invalid request
and storage error are distinct outcomes. `MDBX_CREATE`, `MDBX_DB_ACCEDE`,
embedded NULs, empty and reserved names are not inputs.

`inspect_environment(txn)` reports effective geometry, current environment
and transaction sync modes, physical limits for ordinary tables and the
DUPSORT value ceiling. `Config` is the request, not the result;
`max_dupsort_value_size()` remains a separate application-side cap.
`catalog_entries` includes non-DBI records in the unnamed table. When
that conservative count is insufficient, `named_table_count(txn)` scans
the catalog explicitly. Neither is an allocation guarantee or a count of
free process-local DBI handles.

`EnvironmentInfo::catalog_last_modification` is the unnamed table's
`MDBX_stat::ms_mod_txnid`, from the same stat as `catalog_entries`. It
includes updates to named descriptors and ordinary unnamed rows, not
every possible environment change. No catalog walk is added.
`TableInfo::last_modification` is the corresponding named table value
only on `FlagsMatch`; other statuses leave it zero. No new named handle
is opened. The existing named-table scan is still a diagnostic operation.

Read these values in a pinned reader or before the first mutation in a
fresh writer. After local writes they are raw provider statistics, not
a prediction of the committed state. Zero means no usable evidence; do
not substitute the transaction ID. Modification IDs are not necessarily
consecutive or equal to the reader's snapshot or the writer's ID. They
do not establish comparator identity, writer ownership, completeness or
continuity across a restore. Check the environment incarnation separately.
Rebuild all consumers together when changing these public result layouts.

```cpp
auto guard = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
const auto env = conn->inspect_environment(guard);
const auto orders = conn->inspect_table("orders", guard, MDBX_INTEGERKEY);
if (orders.status == mdbxc::TableStatus::FlagsMatch && !env.write_map) {
    // Apply the application's own policy to orders.entries, env.upper, etc.
}
guard.commit();
```

Keep schema creation separate: a native create probe on an existing empty
table may replace its flags. Inspect before deciding whether creation is
permitted. Neither inspection method is a write primitive; no create, drop,
sync metadata mutation or environment configuration change is performed.
Exclusive environment open is a separate lifecycle policy, not a per-key lock.

Each table opens a named MDBX DBI inside the shared environment. The DBI name is
the table constructor argument, for example:

```cpp
mdbxc::KeyValueTable<std::string, int> orders(conn, "orders");
```

Set `Config::max_dbs` high enough for tests and examples that open several
tables in one environment.

DBI names starting with `_mdbxc_` are reserved for library-owned metadata and
sync system stores. Public table wrappers must reject these names, and incoming
sync `ChangeOp` entries must not target them. Internal store classes open their
own DBIs directly and are the only code paths allowed to use the reserved
namespace.

Read-only configuration:

- `Config::read_only` opens the environment with `MDBX_RDONLY`.
- `BaseTable` detects read-only connections, clears `MDBX_CREATE` from DBI flags,
  and opens the named DBI inside a `TransactionMode::READ_ONLY` transaction.
- Wrappers that open additional DBIs outside `BaseTable` must repeat the same
  read-only path: clear `MDBX_CREATE`, use `TransactionMode::READ_ONLY`, and
  open only existing DBIs. The default
  `HashedKeyValueStore<..., HashedStoreLayout::LargeValues>` does this for its
  `name + "__hash_index"` DBI.
- The named DBI must already exist. Do not add code that creates DBIs or writes
  records when `Connection::is_read_only()` is true.
- `Connection::db_init()` must not call `create_directories()` for read-only
  opens; missing paths should fail through MDBX instead of mutating the
  filesystem.
- Keep table constructor defaults convenient for callers: wrapper constructors
  may keep `MDBX_CREATE` in their default flags because `BaseTable` strips it for
  read-only connections and wrapper-specific DBI open code must do the same.

For choosing between `KeyValueTable`, `ValueTable`, `KeyTable`,
`KeyMultiValueTable`, and `AnyValueTable`, and for their operation semantics, see
`guides/table-api-guide.md`.

## Configuration

Use `Config::pathname` for the database file or directory. Path resolution is
covered by `tests/path_resolution_test.cpp` and documented in
`docs/configuration.dox`.

Important fields include:

- `read_only`
- `writemap_mode`
- `readahead`
- `no_subdir`
- `sync_durable`
- `max_readers`
- `max_dbs`
- `max_dupsort_value_size`
- `relative_to_exe`

`Config::max_dupsort_value_size` is a proactive guard for MDBX_DUPSORT
duplicate values. Check it before writes that store user payload in duplicate
values, and throw `std::length_error` when the configured positive limit is
exceeded.

## Compatibility

- Keep shared headers compatible with C++11.
- Guard C++17-only facilities with the existing `__cplusplus >= 201703L`
  pattern or provide a C++11 fallback.
- Avoid MSVC-specific assumptions; Windows CI targets MinGW.

## Sync Subsystem

The optional replication layer lives under `include/mdbx_containers/sync/`
and is gated by `MDBXC_SYNC_ENABLED`. The full design record with
endianness policy, store layouts, codec contract, and what is explicitly
deferred to v0.2 lives in
[`include/mdbx_containers/sync/DESIGN.md`](../include/mdbx_containers/sync/DESIGN.md).

Operational rules:

- Read `DESIGN.md` before changing any sync header, the `ChangeBatchCodec`
  layout, or any store's key encoding. These are wire-format and on-disk
  contracts; changes break data on disk and break other nodes.
- Endianness policy (LE for payloads, BE only when a key participates in a
  numeric range scan) is documented in `DESIGN.md`. Do not "fix" the BE
  seq field in `ChangeLogStore::encode_key` back to LE — the change was
  intentional and required for correct range scan order.
- `IdentityIndexValue` is an opaque structured payload keyed by a
  length-prefixed composite. Variable-size fields inside the value
  (`storage_key`, `revision_key`) are themselves length-prefixed for
  decoding. Do **not** add an extra outer MDBX-value prefix — the value is
  single-valued per key, so an outer prefix would solve no collision there.
- Tombstones in `IdentityIndexStore` use the `IDENTITY_TOMBSTONE` flag bit,
  not `erase()`. Older incoming batches may still need to resolve the
  logical key; real removal is explicit.
- The four stores each have an `ensure_open()` guard on every public
  method. Calling a method before `open()` throws `std::logic_error` rather
  than silently writing to DBI 0. Do not weaken this guard.
- `ConflictPolicy::Reject` is the v0.1 default. Narrow
  `ConflictPolicy::LastWriterWins` v1 applies only to DBIs durably registered
  by `VersionedKeyValueTable`. Registered DBIs accept only revisioned
  `Put`/`Delete` operations; direct raw writes, clear, and bulk/range paths
  fail closed through a durable registry lookup in `Connection`, independent
  of `SyncEngine` lifetime and capture suppression. Other DBIs retain ordinary
  raw capture on the same engine. The
  `_mdbxc_identity_index` sidecar keeps source version and delete tombstones,
  while `_mdbxc_versioned_dbis` records the contract. Full snapshots may not
  include a registered DBI. `time_unix_ns` remains metadata, not a reliable
  conflict authority. `Custom` is deferred to v0.2.
- `PullRequest::request_full_snapshot=true` starts an explicit source session
  when snapshot export is configured. `ManifestOnly` requires a non-empty
  explicit `FullSnapshotExportOptions::manifest`; without one the source
  returns `PullResponse{ok=false, error_code=SnapshotNotConfigured}`.
  `CompleteUserDatabase` requires that configured manifest to be empty, then
  inventories every named non-reserved user DBI in one stable source read
  transaction. The bounded importer treats `ManifestOnly` as a manual physical
  replacement and accepts `CompleteUserDatabase` only for a fresh replica.
  `SyncWorkerOptions::enable_full_snapshot_fallback` can explicitly drive
  `CompleteUserDatabase` recovery after `SnapshotRequired`.
  `FullSnapshotImportOptions::persist_complete_staging` opt in to durable
  restart resume for that scope; it uses one lazy reserved DBI while incomplete.
  Code that needs machine classification should inspect
  `SyncResponseErrorCode` instead of parsing the human-readable `error` string.
- Pull from a cursor older than retained changelog history fails as
  `PullResponse{ok=false, error_code=SnapshotRequired}`. The response carries no
  batches because applying a later retained batch would produce a sequence gap
  on the receiver. A caller can explicitly drive the bounded fresh-replica
  snapshot session, and `SyncWorker` can opt into the same recovery for a fresh
  `CompleteUserDatabase` target. Its opt-in durable staging can resume an
  unexpired source session after a receiver restart; `ManifestOnly` remains a
  manual import without that fallback.
- Full snapshot implementation notes are in
  `include/mdbx_containers/sync/DESIGN.md`. The manual importer remains separate
  from changelog replay: it accepts user-DBI-only chunks with an immutable
  `snapshot_id`, manifest/tail, and continuation sequence, then commits the
  replacement and cursor bootstrap atomically only at the final page.
- `PushResponse::error_retryable` describes sync-level recovery. Sequence gaps
  are retryable after the receiver catches up from its persistent applied
  cursor; DBI name/flag conflicts, reserved DBI writes, and unsupported
  full-snapshot requests are permanent until the caller changes behavior.
  This flag is independent from `SyncTransportRetryHint`.
- v0.1 sync captures normal write paths for `KeyValueTable`, `KeyTable`,
  `ValueTable`, `SequenceTable`, and `MetadataTable`. `VectorStore` is covered
  indirectly by those internal member tables and also has an explicit schema-v1
  `VectorStoreLogicalAdapter` for add, erase, and clear across its four DBIs.
  Both paths require one authoritative or application-serialized writer.
- Use `SyncCaptureScope` for temporary capture attachment around a bounded
  write phase. Use raw `attach_sync_capture()` / `detach_sync_capture()` only
  for a deliberate component lifecycle and keep the same lifecycle-only rule as
  `Connection`: do not change capture attachment concurrently with table
  operations or active transactions.
- When capture is attached, mutating supported table calls must use
  connection-managed transactions. Caller-created raw writable `MDBX_txn*`
  handles are rejected before mutation because native `mdbx_txn_commit()`
  cannot run the sync pre-commit hook. Caller-created raw read-only
  transactions remain valid for read/search snapshot operations.
- Any exception from capture recording or `flush_in_txn()` marks that write
  transaction as failed for sync capture. The caller must roll it back or let
  the transaction guard abort it; retrying `commit()` is rejected before a
  second flush attempt.
- Nested `SyncCaptureScope` objects are a stack discipline: detach or destroy
  the innermost scope first. Do not replace the connection capture sink through
  raw attach/detach while a scope owns it.
- `KeyMultiValueTable` and `KeyOrderedMultiValueTable` emit no raw v0.1
  `ChangeOp`. Each has a limited opt-in logical adapter: the former preserves
  unordered multiset operations for one writer or causally serialized updates;
  the latter provides append-only ordered delivery from one authoritative
  origin. Their unsupported bulk, destructive-convergence, and ordered-history
  extensions remain deferred in `sync/DESIGN.md`.
- `HashedKeyValueStore` and `AnyValueTable` are not replicated in v0.1 and
  still need their own wire-format designs. Do not add `record_op()` paths for
  either unsupported table without capture/apply code and round-trip tests in
  the same change.
- Unsupported specialized tables must keep emitting no `ChangeOp` while sync
  capture is attached until their wire-format semantics are designed and tested.

## Header Include Discipline

- Supported public include points are `mdbx_containers.hpp` (umbrella for the
  full public surface), the per-domain aggregators `common.hpp`, `tables.hpp`,
  `vector.hpp`, `sync.hpp`, and `sync/transport.hpp`, the root table headers
  such as `KeyValueTable.hpp` and `ValueTable.hpp`, and the public utility
  header `common/backup.hpp`. Explicitly documented concrete transport-backend
  headers under `sync/transports/...` are also public integration entry points.
  Other subdomain headers are internal leaves (`common/...`, `detail/...`,
  `sync/...`, `vector/...`); consumers include them through the aggregator
  that owns their prerequisite order. For example, `common/hashing.hpp` is
  exported through `common.hpp`, not as a supported direct include.
- Header self-sufficiency is required only for supported public entry points,
  not for every internal leaf. A leaf may rely on prerequisites supplied by
  its owning domain umbrella and is not a supported standalone include.
- Leaf headers include only same-domain siblings, implementation fragments,
  standard-library headers, and third-party headers they use directly. Do not
  add a cross-domain project include merely to make a leaf compile in isolation.
- Include spelling documents the dependency boundary. A header includes files
  in its own domain subtree with quoted paths relative to that domain; it uses
  the public `<mdbx_containers/...>` path for a different top-level domain.
  For example, `sync/adapters.hpp` includes its own prerequisites as
  `"config.hpp"`, `"logical.hpp"`, and
  `"logical/adapters/detail/blob_payload.hpp"`, while its table prerequisites
  remain `<mdbx_containers/tables.hpp>` and
  `<mdbx_containers/vector.hpp>`. The root `sync.hpp` likewise includes its
  sibling domain umbrellas as `"sync/core.hpp"` and `"sync/adapters.hpp"`.
- A domain umbrella owns cross-domain prerequisites and their order. It must
  provide the complete dependency closure before including its leaves. For
  example, `sync/adapters.hpp` supplies table and logical-sync prerequisites
  before adapter leaves. `sync/logical.hpp` exports logical delivery and its
  durable state without depending on table-bound adapters.
- Cross-domain project dependencies belong in a domain umbrella or a higher
  public aggregate. Use the stable `<mdbx_containers/...>` path there; never
  add a leading `"../"` chain anywhere.
- When a leaf needs a declaration from another domain, fix the owning umbrella
  and its include order rather than adding a direct leaf-to-leaf dependency.
  This keeps dependency flow visible at domain boundaries and prevents hidden
  back edges and include cycles.
- `common.hpp` is the explicit integration seam for the two narrow sync hook
  interfaces used by header-only `Connection`. It may include those interfaces
  directly; do not extend this exception to other sync implementation headers.
