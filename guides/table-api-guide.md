# Table API Guide

## Purpose

Use this guide when deciding which persistent table class to use or when adding
methods to an existing table. It is written for coding agents that need a quick
operational model without re-reading every public header first.

For exact signatures, still check the relevant header under
`include/mdbx_containers/`. Generated copies under `build-*/include` are not a
source of truth.

## Checked map setup

The experimental MXCT profile is opt-in. For **one existing map** use
`Map::open_checked_existing(config, name)` outside transactions. It selects
Checked on a copy of the configuration, rejects initialization and returns
a reusable map on its own exclusive connection. The reader used for opening
is complete when this call returns. It cannot certify a multi-map application
schema. For that, use one Checked connection and admit every name and its
application metadata together in one read snapshot.

This example initializes an empty store once. **Do not** retry an open in a
less restrictive mode, or treat a catalog without application rows as
permission to create missing tables.

```cpp
mdbxc::Config cfg;
cfg.pathname = "new-checked.mdbx";
cfg.max_dbs = 3;  // two application DBIs and one private catalog
cfg.storage_mode = mdbxc::StorageMode::InitializeEmpty;
using Profiles = mdbxc::KeyValueTable<std::string, std::vector<std::uint8_t>>;
using State = mdbxc::ValueTable<std::uint32_t>;
{
    auto conn = mdbxc::Connection::create(cfg);
    auto txn = conn->transaction();
    Profiles::create_only(conn, "profiles", txn, {{"first", {0, 0xff}}});
    State::create_only(conn, "version", txn, 1u);
    txn.commit();
}
cfg.storage_mode = mdbxc::StorageMode::Checked;
cfg.read_only = true;
auto reader = mdbxc::Connection::create(cfg);
auto read = reader->transaction(mdbxc::TransactionMode::READ_ONLY);
auto rows = Profiles::open_existing(reader, "profiles", read);
auto version = State::open_existing(reader, "version", read);
const auto inventory = reader->inspect_checked_inventory(read);
if (inventory.user_maps != 2 || inventory.internal_dbis != 1 || version.get(read) != 1u)
    throw std::runtime_error("Unexpected schema");
read.commit();
```

On an open connection, `connect()` is a no-op. `connect(cfg)` is also
a no-op if the storage mode matches; it does not reapply any other settings.
After initialization the effective mode is `Checked`, not `InitializeEmpty`.
A different requested mode fails with `MDBX_INCOMPATIBLE` without closing
the environment or replacing its configuration. Use a new connection to
change storage policy.

Geometry settings apply when creating a database. `Checked`, adoption and
`InitializeEmpty` on an existing empty **MDBX environment** keep its stored
geometry; inspect the effective limits before use. A zero-byte or truncated
file is not an empty environment. Use a new path instead of pre-creating a
file. Ordinary writable `Unchecked` opens still apply the native geometry
policy to unmarked databases.

Before a writable open, the library probes existing storage read-only. Only a
missing file permits creation in a creation-capable mode. A failed probe
(including a need for native recovery) is not permission to repair or retry
unchecked. The final handle checks the catalog again. Keep the path and
format stable throughout the call: do not replace the target or reinitialize
its format concurrently. Keep one connection per environment per process.
The lock file can change even on a read-only open. Use a separate offline
copy for recovery; a writable native open is not a forensic reader.

Checked connections require exclusive ownership and the private inventory.
Supported MXFD maps and singletons each count as one `user_maps` entry,
even when empty. Check names, kinds, profiles and application invariants
in the same reader: counting DBIs cannot identify a schema. If creation
fails, roll back the entire writer. A catalog without the expected schema
is not an invitation to fill in missing pieces. Unknown formats, unmanaged
transactions, Sync and other table families are refused.
Do not use native handles to modify the inventory, replace DBIs or change
comparators. Assignment through `BaseTable&` is no longer public; assign
like-typed maps instead. Rebuild consumers.

Strings and default-allocator vectors of `char`, `unsigned char`, `uint8_t`
or (C++17) `std::byte` represent the same raw octets. Embedded zeros are
data, not terminators. This profile does not validate any nested payload.
For an application-specific byte grammar, encode both keys and values
before calling the map. Use one fixed application key in such a map for a
custom singleton: `ValueTable` itself has no application codec parameter.
Never infer the grammar of an old record from its length or its DBI flags.

Name an application codec with `using Format = mdbxc::EncodedMapOptions<11, 22, 1>;`
(choose your own stable ID and revision). `const`, `volatile` and their
combination denote the same contract, including `decltype` of a constexpr
object. Do not derive from this final type or pass a reference as the map
policy. Plain octet maps and other IDs or revisions cannot open its DBI.

Earlier experimental builds could record a qualified or derived codec as
plain strings. That catalog entry cannot distinguish such bytes from a real
plain map. Quarantine suspect stores, including unmarked ones. Recover the
original codec from independent application records, verify an offline copy
and re-export into a fresh Checked store with an explicit codec. If the
identity is unknown, stop. Do not relabel an existing entry or infer its
format from a successful read.

The default unchecked profile rejects marked environments but cannot
identify old unmarked codecs. Do not infer the format from flags or a
successful read. `Connection::adopt_v101_copy` is restricted to an offline
copy with complete independent evidence for same-ABI v1.0.1 unsigned
32/64-bit keys and unsigned 32-bit values. Never adopt signed keys this way.

## Storage Lifetime

For a service or desktop application, separate setup from operations:

| Lifetime | What to keep |
| --- | --- |
| Application store | One shared `Connection` per environment in the process. `Connection::create(config)` opens it immediately. |
| Worker by default | Reusable table wrappers on that connection. Share an instance concurrently only where explicitly supported. |
| Operation or batch | A short transaction on the calling thread. Keep cursors, borrowed bytes and scratch storage local to the operation. |

### Setup versus requests

Pass the host's connection to each table. Passing `Config` instead tries
to open a new environment, even for the same path, and can fail with
`MDBX_BUSY`.

Construct ordinary wrappers **before** starting a request transaction.
They open their DBIs in their own transactions, using a writer on a writable
connection even when the table already exists. Reconstructing a wrapper on
every read can therefore queue behind writers. Constructing it inside an
active transaction on the same connection and thread attempts to nest
transactions and throws `std::logic_error`.

For an isolated operation use the automatic transaction. For a group, pass
one `Transaction` to all participating tables, including any precondition
checks in the writer. A DBI is a handle, not a snapshot. A new reader sees
new commits through the **same** tables. Finish it before waiting on a
client or switching threads; a long-lived reader can prevent space reuse. See
`examples/single_transaction_demo.cpp` for one writer and one reader across tables.

### After disconnect

When the environment closes, discard its wrappers, sequences and transaction
guards. On reconnect open the tables once, then construct new `TableSequence`
objects from them. The same connection, file, table name or DBI number is
not proof that an old handle still refers to the same table.

- A retired wrapper reports `is_connected() == false` even if its underlying
  `Connection` has reopened. Calling `connect()` on the wrapper only opens
  the connection; it cannot rebind the table.
- Access through a retired table or sequence throws `std::invalid_argument`
  before using its DBI. Bounded reads return `ReadStatus::InvalidTransaction`
  without spending the budget or invoking a visitor. A completed managed
  writer cannot restart on a reopened connection.
- Reconstruct `VectorStore` too: its cached search rejects a retired store
  even when an empty index would otherwise answer without reading the DB.
- An idempotent `connect()`, a refused `disconnect()` (`MDBX_BUSY`) or a
  `shutdown_for()` timeout does not retire the environment. A timed-out
  shutdown still blocks new transactions, including writer restarts.

This check is local to the managed environment lifetime. Do not drop or
close native DBIs behind wrappers. Stop workers and detach capture before
closing; recreate sync engines, adapters and native stores on the new
environment. Never reuse raw environment, transaction or cursor pointers.

### What must be atomic?

- **Existing tables:** write records, indexes and metadata in one transaction.
  Rollback undoes the writes, not DBIs created by earlier constructors.
- **Initial setup:** ordinary constructors work if empty tables may remain
  after a failure. If even the DBI names and initial records must appear
  together, check for absence, create and seed in the **same writer**.
  A prior inspection followed by ordinary constructors is not atomic.
  Environment files themselves are outside the transaction.
- **Reopen:** for `KeyValueTable`, pass `MDBX_DB_DEFAULTS` instead of the
  default create flag if a missing DBI is an error. Verify the application's
  schema and metadata before serving requests; matching DBI flags cannot
  prove a compatible codec. An open or validation error alone is not
  permission to initialize a new store.
  See [numeric key compatibility](numeric-key-compatibility.md) before
  reusing older databases or copying their physical records.

Check which setup operations your pinned version and table type support.
If a required creation guarantee is missing, isolate that gap in setup.
It does not require replacing ordinary typed reads, writes or transaction
management with native MDBX calls.

If startup is slow, time environment open, table binding, validation and
index rebuilding separately. Defer only work that is not required for
correct answers. Lazy setup must still finish once before exposing the
store; it does not belong inside each request transaction.

## Quick Selection

| Need | Use | STL analogue | Notes |
| --- | --- | --- | --- |
| One value per key | `KeyValueTable<K, V>` | `std::map` | Default choice for durable key-value storage. |
| One value per string/byte key with hash lookup | `HashedKeyValueStore<K, V, H, Layout>` | `std::map` | Uses a hash bucket index and verifies original key bytes. |
| One true singleton object in a named table | `ValueTable<V>` | persistent variable | Best for metadata, config snapshots, module state, schema/version records, and checkpoints. |
| Unique keys only | `KeyTable<K>` | `std::set` | Stores serialized keys with empty values. |
| Multiple values per key | `KeyMultiValueTable<K, V>` | `std::multimap` | Preserves repeated identical `(key, value)` pairs. |
| Ordered values per key | `KeyOrderedMultiValueTable<K, V>` | grouped append log | Preserves repeated values and current append order within each key. |
| Append-only stable-id sequence | `SequenceTable<V>` | `std::vector`-like append, but sparse | Stable uint64_t ids; erase does not shift indices. |
| Different value types by key | `AnyValueTable<K>` | Heterogeneous key-value store | Caller names value type on each access. |

Choose the narrowest table that represents the data:

- Use `KeyTable` for membership, tags, IDs, indexes, and "seen" sets.
- Use `KeyValueTable` for configuration, object snapshots, latest state, and
  any model where a key has one current value.
- Use `ValueTable` for a true singleton object scoped by table name, such as
  storage metadata, app/config snapshots, module state, scheduler state,
  schema/version records, and durable checkpoints.
- Use `HashedKeyValueStore` when keys are strings or byte vectors and a compact
  hash-index lookup path is preferable to ordering by full original key bytes.
- Use `KeyMultiValueTable` for event lists, secondary indexes, histories, and
  any model where repeated values for the same key must remain visible but
  unordered multiset reconciliation is enough.
- Use `KeyOrderedMultiValueTable` when repeated values for one key must remain
  visible in their current append order, such as per-entity timelines or ordered
  histories.
- Use `AnyValueTable` only for small heterogeneous keyed settings where values
  under one stable key domain genuinely need different C++ types. It is not a
  replacement for schema design or a typed singleton object.
- Use `SequenceTable` for profiles by id, event logs, histories, tasks/signals
  with stable numeric ids, and any append-only sequence where sparse indices are
  acceptable.

## Common Table Contract

All public table classes follow the same broad shape:

- They live in `namespace mdbxc` and inherit `BaseTable`.
- They are header-only templates under `include/mdbx_containers/`.
- They provide constructors from `std::shared_ptr<Connection>` and `Config`.
- Constructor `name` opens a named MDBX DBI; increase `Config::max_dbs` when
  tests/examples open several named tables in one environment.
- Names starting with `_mdbxc_` are reserved for internal metadata and sync
  stores. Public table wrappers reject them; choose an application-specific
  prefix instead.
- With `Config::read_only = true`, constructors open existing DBIs using a
  read-only transaction. `BaseTable` clears `MDBX_CREATE` automatically, so
  wrapper defaults can stay the same, but the DBI must already exist and write
  methods should fail through MDBX. Wrappers with internal secondary DBIs must
  apply the same rule to those DBIs too.
- Default `HashedKeyValueStore` uses `LargeValues` and consumes two DBIs per
  logical store: records plus `name + "__hash_index"`. In read-only mode both
  DBIs must already exist.
- `HashedStoreLayout::SmallValues` uses one DUPSORT DBI and stores user payload
  inside duplicate values, so respect `Config::max_dupsort_value_size`.
- Public methods accept an optional `MDBX_txn*` where relevant.
- Omit an optional raw transaction (or pass `nullptr`) to reuse the current
  thread transaction or create an automatic one. This is **not** the meaning
  of an inactive `const Transaction&`.
- Ordinary `const Transaction&` overloads check for an active guard on the
  table's connection and calling thread before delegating to the raw API.
  Reads accept readers and writers; mutations require a writer, even for
  empty inputs. Completed, reset, moved-from or otherwise unsuitable guards
  throw `std::invalid_argument` without invoking the operation or choosing
  another transaction. Bounded reads keep their `ReadStatus::InvalidTransaction`
  result. Passing `txn.handle()` explicitly discards these guard checks.
- A supplied `MDBX_txn*` or `Transaction` must belong to the current thread.
  Do not pass transaction handles or MDBX cursors across threads.
- A supplied `MDBX_txn*` or `Transaction` must also belong to the same MDBX
  environment as the receiving table wrapper. Foreign-environment handles are
  rejected with `std::invalid_argument` before DBI handles are used.
- Table wrapper instances are not synchronization primitives. For concurrent
  workers, prefer separate wrappers per thread over the same shared
  `Connection`, or protect one shared wrapper with an external mutex.
- `connect()`, `disconnect()`, `configure()`, and `Connection` destruction are
  lifecycle operations outside concurrent table activity.
- For application stop paths, call `Connection::shutdown()` or
  `shutdown_for(timeout)` from a non-transaction owner thread. Use
  `disconnect()` only when all transaction handles/cursors are already gone.
- Raw MDBX work belongs in private `db_*` helpers.
- Raw MDBX return codes go through `check_mdbx()`.
- Serialization uses `SerializeScratch`, `serialize_key()`,
  `serialize_value()`, and `deserialize_value()`.
- Keep C++11 support. Guard `std::optional`, `std::filesystem`, structured
  bindings, and other C++17 features.

### Atomic setup and strict reopen

Use `KeyValueTable::create_only` when **new names and initial rows** must
appear together. Ordinary constructors use independent transactions. For
example, given an open writable `conn` and two new names:

```cpp
using Rows = mdbxc::KeyValueTable<std::string, std::string>;
auto setup = conn->transaction(mdbxc::TransactionMode::WRITABLE);
Rows::create_only(conn, "records", setup);
Rows::create_only(conn, "schema", setup, {{"version", "v1"}});
setup.commit();

auto reader = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
auto rows = Rows::open_existing(conn, "records", reader);
auto schema = Rows::open_existing(conn, "schema", reader);
if (schema.at("version", reader) != "v1")
    throw std::runtime_error("Unsupported schema");
reader.commit();
// Reuse rows and schema with new transactions.
```

- **Create:** check any other preconditions in the same writer. No
  provisional wrapper escapes. A duplicate name or seed key fails the
  setup; roll back the whole writer or let the guard abort. For small
  deterministic seeds, readback compares final bytes with a second
  serialization before commit. This checks what was stored in this
  transaction, not codec semantics or durability. Ordinary puts do not
  pay for this check.
- **Attach:** on reopen run only the reader step. If another creator won
  the race, end the failed writer first. Verify all required tables and
  application metadata in one snapshot before serving requests. An attach
  failure cannot undo an earlier commit and is not permission to recreate.
- **Scope:** these are table-specific factories, not `BaseTable` methods.
  The analogous `ValueTable` factories require Checked storage.
  The example uses an application map, not the tagged `MetadataTable`
  format. Already-open tables, including `MetadataTable`, can share a
  writer for updates without these factories. For replicas, see “Atomic setup
  and raw replication” in the [Sync coverage matrix](sync-table-coverage.md).

### Comparator evidence and compatibility

`inspect_table_for<KeyT>` checks persistent flags, not the comparator or
key width. Strict open requires evidence of the built-in order and checks
the width of a populated `INTEGERKEY` table. An empty table has no width
to inspect. All users must agree on the key type and codec.

- **Strict first:** `create_only` and `open_existing` track their own
  bindings even with the default `Config::track_table_bindings = false`.
- **Ordinary or managed sync first:** set `track_table_bindings = true`
  before connecting if strict opens will follow. The flag records
  provenance at first bind; it cannot certify an unknown live comparator.
  Do not try to change a live comparator to prove its identity.

MDBX owns DBI lifetime and rollback. The connection keeps non-owning
evidence until disconnect, not a persistent schema. A reader whose
snapshot lacks the name gets a miss. A reader seeing a just-committed
name waits for local publication of that evidence. Ordinary CRUD on
bound tables does not take the binding lock. After reconnect, validate
the application schema and build new wrappers.

**C++17 compatibility:** `Config` has 18 public fields. The 17th is
`track_table_bindings`, the 18th is `storage_mode` (default: `Unchecked`).
Structured bindings with 16 or 17 names no longer compile. Prefer named
assignments after default construction; positional initialization is disabled.
The earlier modification-ID additions to `TableInfo` and `EnvironmentInfo`
are separate changes. Rebuild consumers together.

### Sharing a committed table

A shared connection does not imply a shareable table wrapper. Concurrent
use of one instance requires **both** the conditions below and a listed
operation on the exact table type.

#### Required conditions

Complete initialization and commit before publishing the wrappers to
workers. Keep the environment, DBI bindings, built-in ordering and codecs
fixed until all calls and transactions have finished. Do not concurrently
move, reassign, close, drop, reconfigure or destroy these objects. After
disconnect/reconnect construct new wrappers even if the Connection object
has not changed. The previous DBI number is not a reusable identity.

Use a separate active managed transaction on each calling thread on the
same connection (read-only for reads, writable for changes); automatic
`at` is also covered on an idle caller thread. Reads can overlap. MDBX
admits one writer per environment. For a common snapshot or an atomic update
use one explicit transaction, not a series of independent calls.

Keep all mutable arguments, outputs, read budgets, cursors and callback
state private to each call. Callbacks run synchronously: do not reenter,
change the transaction or retain borrowed data. Custom comparators, codecs,
hashers and arbitrary hooks require separate guarantees. If using sync
capture, keep one standard `ThreadLocalChangeAccumulator` attached to just
this connection for the entire workload. Attach or detach only while idle.
This is not a concurrency guarantee for sync engine operations, other
methods, other specializations, or wrappers owning mutable indexes.

#### Qualified operations

- `KeyValueTable<std::string, std::string>` opened via `open_existing`:
  read `at`, `contains`, `count`, `with_bytes`, `scan_prefix` (either
  direction), and explicit `scan_from` (forward or reverse); write `insert`,
  `insert_bytes`, `insert_or_assign`, and `store_bytes`.
- `KeyTable<std::uint64_t>` using built-in integer order: read `contains`,
  `count`, and `for_each_range`; write `insert`.
- For an ordinary `KeyValueTable<std::string, std::string>` opened with
  the default constructor flags and built-in order, the qualified subset
  is `find` with an explicit reader or writer and `insert_or_assign` with
  an explicit writer. This does not certify the order of an unknown DBI.

For other combinations use per-thread wrappers on the shared connection
or external synchronization. `transaction_table_test` and its no-sync
variant exercise an overlapping scan and commit, old and renewed snapshots,
strict opens during publication and reconnection without stale evidence.

### Composite Keys

`CompositeKey<P1, ..., PN>` is a typed key for an MDBX table whose ordering
depends on two to five components. It supports integral types up to 64 bits,
`bool`, `float`, `double`, `std::string`, and `std::vector<uint8_t>`. Integral
components use the same canonical 32-/64-bit storage widths as ordinary table
keys, independent of LP64 versus LLP64 platform data models.

- Its serialized form preserves lexicographic component ordering under MDBX's
  normal bytewise comparator, so it is suitable for prefix-oriented key layouts
  and table range reads.
- Strings and byte vectors are binary-safe; embedded zero bytes are preserved.
- `float` and `double` reject NaN keys, matching the ordinary table-key rule.
- Do not use an arbitrary application's `to_bytes()` format as a component
  unless a separate order-preserving component codec is defined.

## Bulk Semantics

Bulk methods are similar across tables, but they do not all mean the same thing:

| Method | General meaning |
| --- | --- |
| `load(out, txn)` | Adds table content into an existing output container; do not assume it clears `out`. |
| `retrieve_all(txn)` | Returns a fresh container populated from the table. |
| `operator()()` | Convenience wrapper around `retrieve_all()`. |
| `append(source, txn)` | Adds/upserts source data without deleting unrelated table records. |
| `reconcile(source, txn)` | Synchronizes table content to the source using class-specific rules. |
| `operator=(source)` | Convenience wrapper around `reconcile(source)`. |

Important differences:

- `KeyValueTable::append()` upserts source keys and leaves stale keys intact.
- `KeyValueTable::reconcile()` upserts source keys and deletes stale keys.
  Membership uses the active MDBX key comparator, not byte identity or
  `std::hash<KeyT>`. Custom ordering still requires consistent configuration
  at every open; comparator identity is not part of a replicated batch.
- `HashedKeyValueStore::append()` and `reconcile()` follow `KeyValueTable`
  one-value-per-key semantics while maintaining the hash index.
- `KeyTable::append()` inserts missing keys and ignores duplicates.
- `KeyTable::reconcile()` currently clears the table and appends source keys.
- `KeyMultiValueTable::append()` inserts every source pair as a stored pair.
- `KeyMultiValueTable::reconcile()` compares pair multiplicity, keeps matching
  records, deletes surplus records, and inserts missing records.
- `KeyOrderedMultiValueTable::append()` appends after the currently last value
  for that key.
- `KeyOrderedMultiValueTable::replace_with()` clears the table and appends
  source pairs in source iteration order.

## KeyValueTable

`KeyValueTable<K, V>` is the default map-like table. It stores one serialized
value per serialized key.

Write methods:

- `insert(key, value)` and `insert(pair)` write only if the key is absent.
- `insert_or_assign(key, value)` and `insert_or_assign(pair)` upsert.
- `append(container)` upserts all source pairs.
- `reconcile(container)` upserts source keys and removes keys not present in
  the source.
- `clear()` removes all pairs.

For comparison-equal keys the first stored physical key survives until
deletion or clear. The last upsert supplies its value. This also applies
within one batch and after a reentrant update callback. On an unverified
order the writer looks up the current representative and owns its bytes
through mutation and capture. A fresh built-in bind, a strict open or a
tracked built-in binding avoids this extra lookup. Flags alone do not.
Provision the same comparator before reopening a custom table on each
peer. See “Supported Capture Contract” in the
[Sync coverage matrix](sync-table-coverage.md).

Read/meta methods:

- `at(key)` returns a value or throws `std::out_of_range`.
- `try_get(key, out)` returns a success flag.
- `find(key)` returns `std::optional<ValueT>` in C++17.
- `find(key)` in C++11 returns `std::pair<bool, ValueT>`.
- `find_compat(key)` is the pair-based compatibility form.
- For explicit physical admission see “Bounded reads” below.
- `range(from_key, to_key)` returns key-value pairs inside an inclusive key
  range using a cursor scan. It defaults to `std::map`; use
  `range<std::vector>()` for MDBX iteration-order pairs.
- `range_values(from_key, to_key)` returns only values for the same range. It
  defaults to `std::vector`; use `range_values<std::set>()` when container
  semantics should deduplicate values.
- `contains(key)`, `count()`, `empty()`, and `erase(key)` mirror map-like
  metadata/removal operations.
- `operator[]` returns an assignment proxy.

Restrictions and common mistakes:

- Converting `operator[]` to a value first tries a read. After a miss,
  the writer reads again and only inserts a default if still absent.
  A competing insert is returned, not overwritten or captured again.
  A borrowed writer controls commit or rollback; a borrowed reader can
  read a hit but cannot create a missing row. Assignment is still an
  upsert. Use `find` for a lookup that never creates. This also applies
  to both hashed layouts, which remain outside raw Sync capture.
  See `map_atomicity_test` and its no-sync variant.
- Vector bulk input can contain duplicate keys; later writes overwrite earlier
  writes for the same key.
- Retrieval into unique-key containers follows the container's own insertion
  rules.
- `range()` and `range_values()` scan in MDBX key order before the requested
  output container applies its own ordering or deduplication rules.

Use it for:

- Current state by ID.
- Name-to-value maps.
- Durable settings.
- Object snapshots where one key has one authoritative value.

Avoid it when:

- Repeated values for a key are meaningful. Use `KeyMultiValueTable`, or
  `KeyOrderedMultiValueTable` when their order is meaningful too.
- Only membership matters. Use `KeyTable`.

### Bounded reads

The additive methods on `KeyValueTable` use the same serializers and DBI.
They do not change `find`. Supply a live read or write guard for a shared
snapshot (including own writes); omit it only on an idle connection thread. These methods do
not accept raw pointers or fall back from an invalid guard.

```cpp
mdbxc::ReadLimits limits;
limits.max_probes = 65;
limits.max_records = 64;
limits.max_key_bytes = 128;
limits.max_value_bytes = 4096;
limits.max_bytes = 16384;
mdbxc::ReadBudget budget(limits);
auto read = table.connection()->transaction(mdbxc::TransactionMode::READ_ONLY);
auto status = table.with_value_view("doc:1", budget, [](mdbxc::MappedBytes value) {
    // Inspect value.data[0..value.size) synchronously. An empty value is valid.
    (void)value;
}, read);
if (status == mdbxc::ReadStatus::Complete) {
    status = table.for_each_prefix_view("part:", budget,
        [](mdbxc::MappedBytes, mdbxc::MappedBytes) { return true; }, read);
}
read.commit();
```

- `find_bounded(key, out, budget, read)` decodes only after admission.
  `with_value_view` calls once on a hit. Misses return `NotFound`.
- `for_each_range_view(from, to, ...)` is inclusive in table comparator
  order. `for_each_prefix_view` is a physical byte-prefix filter on a full,
  budgeted scan, charging nonmatches too. Flags cannot prove comparator
  identity, and a custom comparator can interleave prefix matches. This
  overload makes no fast-seek promise. An empty prefix accepts every row.
  Prefix rejects INTEGERKEY; both reject duplicate DBIs. A scan may
  complete empty. Return false for `Stopped`.
- Views expire at callback return. No retention, reentry, transaction
  movement/reset/renew/end, mutation of the inputs or budget, or concurrent
  use. While a visitor runs, managed commit/rollback and mutations through
  BaseTable's transaction dispatcher on that thread throw std::logic_error
  before invalidating mapped bytes. The caller must not move or destroy the
  guard or use native handles or other invalidating operations. A changed
  activation stops traversal. Throwing unwinds the cursor.
  No visitor side effects are rolled back; stage partial results locally.
- Each probe includes hits, misses or boundary lookahead. Every in-range
  row consumes physical key + value bytes and one record before filtering.
  Point reads also charge the stored key, even if a comparator equates it
  to a shorter query. Full-filter prefix scans charge every visited row,
  including nonmatches. Strict byte-prefix scans stop before charging the
  first row outside the prefix. The first over-limit row consumes a probe
  but is neither delivered nor decoded;
  `LimitExceeded` is sticky. All limits default to unlimited, zero is literal.
  Decoder counters cover owning decode attempts, not user callback work.
  Physical limits do not bound custom key encoding or decoded graphs.
- Invalid guards and incompatible layouts have explicit statuses. Built-in
  decoder runtime errors are `MalformedValue`. Storage failures remain
  `MdbxException`; allocation and visitor failures propagate.

### Paginating a byte prefix

Use a `KeyValueTable<std::string, std::string>` obtained with
`open_existing` as shown in “Atomic setup and strict reopen”. Keep the
wrapper; pass a live transaction on each call. The same reader keeps the pages in one
snapshot. A new transaction seeks in its own snapshot.

For the first page call `rows.scan_prefix(view(prefix), budget, visit, read)`.
To continue, pass the **full physical key** of the last processed row, not
its suffix. Copy it before the callback returns. Keep that input separate
from the new page:

```cpp
const auto view = [](const std::string& s) {
    return mdbxc::MappedBytes{reinterpret_cast<const unsigned char*>(s.data()), s.size()};
};
const std::string prefix = "A:";
const std::string previous = "A:2"; // last full key copied on the previous page
std::vector<std::string> page;
const auto visit = [&page](mdbxc::MappedBytes key, mdbxc::MappedBytes) {
    page.emplace_back(reinterpret_cast<const char*>(key.data), key.size);
    return page.size() < 64;
};
const auto status = rows.scan_prefix(view(prefix), view(previous), budget,
                                     visit, read, false, true);
```

- `exclusive=true` skips an equal key, not the next key if the continuation
  has disappeared. With `reverse=true` the scan seeks downwards. Both flags
  default to false. An empty prefix behaves like `scan_from`; an empty
  start key is a key, not a first-page marker.
- Keep both input spans valid and unchanged until the call returns, including
  during callbacks. Borrowed row views expire when each callback returns.
- The continuation overload checks transaction and table admission, then a
  previously exhausted budget. A null nonempty span or a start key shorter
  than the prefix throws `std::invalid_argument`. A nonempty prefix on a
  wrapper without verified byte order returns `IncompatibleTable`.
- Before comparing bytes, a start key exceeding `max_key_bytes` exhausts the
  budget and returns `LimitExceeded`. Otherwise a key exceeding the
  environment limit throws `std::length_error`. Finally, a start key outside
  the prefix throws `std::invalid_argument`. These checks use no probes.
  The original overload without a start key can still filter the whole
  table when byte order is unverified.
- A boundary check consumes one probe, but a neighboring key or value is
  never charged to the record or byte limits. The start key itself must fit
  `max_key_bytes`. Use a shared budget to bound the entire operation.
- `Complete` means the range ended, possibly with an empty page.
  `Stopped` means the visitor stopped; another page is not guaranteed.
  `LimitExceeded` is a refusal, not end of range. It can occur even after
  the last matching row if no boundary probe is left. A refused budget
  cannot be reused for a retry.

## HashedKeyValueStore

`HashedKeyValueStore<K, V, H, Layout>` is a map-like table for `std::string` and
byte-vector keys. It stores one value per original key and keeps a separate
hash index for lookup by default. Hash collisions do not affect correctness
because reads, updates, and deletes compare the stored original key bytes after
selecting the hash bucket.

Write/read methods mirror `KeyValueTable` for point lookups and full-table
retrieval: `insert()`, `insert_or_assign()`, `append()`, `reconcile()`,
`at()`, `try_get()`, `find()`/`find_compat()`, `contains()`, `erase()`,
`count()`, `empty()`, `clear()`, `load()`, and `retrieve_all()`. It does not
expose original-key `range()` because records are ordered by hash buckets.

Restrictions and common mistakes:

- The default `XXH3Hasher` is non-cryptographic and only accelerates lookup.
- Use `SipHashHasher` or another stable keyed hasher when external users can
  choose many keys.
- Reuse the same hasher and key material for existing data; changing them makes
  existing records unreachable through normal key lookup until rebuilt.
- The default `HashedStoreLayout::LargeValues` keeps payload bytes out of
  DUPSORT duplicate values. Records use unique 16-byte keys (hash + ordinal);
  the constructor rejects `MDBX_DUPSORT` and `MDBX_INTEGERKEY` on this DBI.
- `HashedStoreLayout::SmallValues` stores the complete packed record under
  `hash64`. The constructor rejects `MDBX_DUPFIXED` and `MDBX_INTEGERDUP`:
  packed duplicates can change length on replacement.
- Increase `Config::max_dbs` by two per default LargeValues store. SmallValues
  consumes one DBI.
- Do not open the same DBI name with different layouts; the physical formats
  are incompatible. Neither layout accepts `MDBX_DB_ACCEDE`: existing flags
  must not replace the required layout. Actual flags are checked on both
  records and index handles. Use `MDBX_DB_DEFAULTS` to open an existing
  store created with default flags. This does not verify comparator, hasher
  or value codec identity.

Both layouts check each row's packed size **before** its first mutation.
A size rejection (`std::length_error`) on a single row leaves a borrowed
writer usable. If an exception interrupts a hashed operation after a
successful mutation, even on an earlier row of `append` or `reconcile`, the
library marks the **whole** writer as failed via `mdbx_txn_break`. A caught
exception cannot turn a partial update into a committed one. Roll back the
borrowed transaction (or abort the native writer) before retrying. Do not
assume a writer is reusable after a native error. An automatic transaction
rolls back on failure. Hashed writes are not captured for raw replication.

Use it for:

- URL, path, token, string ID, ticker, or byte-key domains where full-key MDBX
  ordering is not the desired lookup shape.
- Key domains with potentially long keys where a hash bucket narrows lookup
  before original-key verification.

## DUPSORT value limits

`Config::max_dupsort_value_size` proactively rejects oversized duplicate values
before `mdbx_put` when set to a positive value. A non-positive value (default
`-1`) disables only the application cap. The cap applies to stored duplicates
in `KeyMultiValueTable` and `KeyOrderedMultiValueTable`. In a hashed store:

- `SmallValues`: count 8 bytes of key length + original key bytes + serialized
  value bytes. The entire duplicate must also fit the native page-dependent
  limit (`inspect_environment(txn).max_dupsort_value_bytes`).
- `LargeValues`: the cap applies to the **8-byte ordinal** when adding an
  index entry, not to the record payload. Replacing an existing record needs
  no new index entry. Its packed bytes must fit the native non-DUPSORT limit.

## KeyTable

`KeyTable<K>` is the set-like table. It stores unique serialized keys with empty
MDBX values.

Write methods:

- `insert(key)` writes only if the key is absent and returns whether it inserted.
- `append(container)` inserts missing keys and ignores duplicates.
- `reconcile(container)` clears the table and appends source keys.
- `clear()` removes all keys.

Read/meta methods:

- `contains(key)` checks membership.
- `range(from_key, to_key)` returns stored keys inside an inclusive key range
  using a cursor scan. It defaults to `std::set`; use `range<std::vector>()`
  for MDBX iteration-order keys.
- `count()` returns stored key count.
- `empty()` checks whether the table has no keys.
- `erase(key)` removes one key.
- `load(container)`, `retrieve_all()`, and `operator()()` load key sets.

Restrictions and common mistakes:

- There is no user value. Do not encode payloads into fake keys unless the data
  is truly a set.
- `reconcile()` is replacement-oriented and not an incremental set diff.
- Key order follows MDBX key ordering, not insertion order.
- `range()` scans in the same MDBX key ordering before the requested output
  container applies its own ordering or deduplication rules.

Use it for:

- Tags, membership flags, unique IDs, and secondary "exists" indexes.
- Durable deduplication sets.

Avoid it when:

- A key needs a payload. Use `KeyValueTable`.
- A key needs multiple payloads. Use `KeyMultiValueTable`, or
  `KeyOrderedMultiValueTable` when per-key order is part of the model.

## ValueTable

`ValueTable<V>` stores one strongly typed value in a named MDBX table. It is the
right shape for a real singleton object: the table name identifies the object,
and there is no caller-visible key. It uses a fixed internal key and exposes
value-oriented operations instead of asking the caller to remember a sentinel
key.

Write methods:

- `set(value)` upserts the singleton value.
- `insert(value)` writes only when the singleton is absent.
- `update(fn)` reads the value, applies `fn(ValueT&)`, writes it back, and
  returns whether a value existed.
- `erase()` removes the singleton value.
- `clear()` removes all physical rows from the DBI.

Read/meta methods:

- `get()` returns the value or throws `std::out_of_range`.
- `try_get(out)` returns a success flag.
- `find()` returns `std::optional<ValueT>` in C++17 and a pair in C++11.
- `find_compat()` is the pair-based compatibility form.
- `get_or(fallback)`, `has_value()`, `count()`, and `empty()` expose singleton
  state.

Restrictions and common mistakes:

- `count()` is logical and returns `0` or `1`.
- In Checked storage the singleton has its own kind, not the profile of a
  general map with a `uint32_t` key. Binding requires either an empty DBI or
  exactly the zero key. Older readers unaware of this kind reject it.
- In Unchecked storage other wrappers could add extra rows. Do not clear an
  unfamiliar DBI to repair it: `clear()` deletes **all** its physical rows.
  Identify the old layout on an offline copy and migrate into a new store.

Use it for:

- `StorageMetadata`, schema version records, migration state, and other
  database metadata.
- `AppConfigSnapshot`, `ModuleState`, `SchedulerState`, and other coherent
  single-object state.
- Durable checkpoints, last-run summaries, cache manifests, and snapshots that
  should have exactly one current value.

Avoid it when:

- Multiple records share one schema, for example profiles by ID or state by
  account. Use `KeyValueTable<K,V>`.
- The data is a set of IDs or flags without payload. Use `KeyTable`.
- Values need different C++ types under user keys and are not one coherent
  object. Use `AnyValueTable`.

## SequenceTable

`SequenceTable<ValueT>` is a persistent appendable table with stable uint64_t
indices. Indices are stable record identifiers: erasing a record does not shift
following indices, and `append()` uses the maximum existing index plus one.

Write methods:

- `append(value)` stores a value at the next available index and returns the
  assigned index.
- `append_many(container)` appends every value from a container and returns a
  vector of assigned indices.
- `insert_or_assign(id, value)` and `set(id, value)` write a value at a
  caller-chosen index, creating holes when the index was not previously used.
- `erase(id)` removes the record at the given index.
- `clear()` removes all records.

Read/meta methods:

- `at(id)` returns the value or throws `std::out_of_range`.
- `try_get(id, out)` returns a success flag.
- `find(id)` returns `std::optional<ValueT>` in C++17.
- `find_compat(id)` is the C++11 pair-based compatibility form.
- `contains(id)`, `count()`, and `empty()` expose table state.
- `first_index()` / `first_index_compat()` return the smallest stored index.
- `last_index()` / `last_index_compat()` return the largest stored index.
- `load(values)`, `retrieve_all()` return values in ascending index order.
- `load_entries(entries)`, `retrieve_entries()` return `(index, value)` pairs in
  ascending index order.
- `range(from, to)` returns `(index, value)` pairs for an inclusive index range.

Behavior:

- `append()` uses `max(existing_id) + 1`. If the table is empty, the first
  appended id is 0.
- `erase()` leaves holes. Following indices are not shifted.
- `set()` / `insert_or_assign()` can create holes at arbitrary indices.
- `retrieve_all()` returns only existing values in index order; holes are not
  represented.
- `retrieve_entries()` and `range()` return real `(id, value)` pairs so holes
  are visible by absence.
- `range(from, to)` is inclusive on both ends. Returns an empty vector when
  `from > to` or when no indices fall in the range.

Restrictions:

- No `insert(pos)`, `push_front`, `pop_front`, `pop_back`, `compact`, or
  `operator[]`.
- `append()` is not atomic across concurrent transactions; use external
  synchronization or a single transaction when concurrent appends must not
  collide.

Use it for:

- Profiles by id, event logs, histories.
- Tasks or signals with stable numeric identifiers.
- Append-only logs where sparse indices are acceptable.

Avoid it when:

- Dense positional access is needed. Use an in-memory `std::vector`.
- Key-value semantics with arbitrary keys are needed. Use `KeyValueTable`.

## TableSequence

`TableSequence` is a per-table allocator for positive uint64_t identifiers. It
binds to an existing table wrapper and uses MDBX's table sequence metadata; it
does not inspect or write the table's records.

Use it when a transaction needs an identifier that must commit atomically with
other table writes:

```cpp
mdbxc::KeyValueTable<uint64_t, std::string> orders(conn, "orders");
mdbxc::TableSequence order_ids(orders);

auto txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);
const uint64_t id = order_ids.next(txn);
orders.insert(id, "new", txn);
txn.commit();
```

- `current(txn)` reads the last allocated value. It accepts read-only or
  writable transactions.
- `next(txn)` reserves one identifier and returns it.
- `reserve(count, txn)` reserves a contiguous range and returns its first id.
- Allocation is local to one MDBX DBI, starts at 1, and is committed or rolled
  back with the supplied writable transaction.
- It is not a cross-database or cross-replica identity scheme. Do not use it
  as a distributed identifier allocator.
- Its MDBX sequence metadata is not represented as a separate sync change
  operation. Replicas must not rely on independently allocated sequence values
  being equal.

## MetadataTable

`MetadataTable` stores collection or component metadata under string keys. It
supports `std::string`, `uint32_t`, `uint64_t`, `int64_t`, `double`, and `bool`.
Each stored value carries a type tag, so reading a present key through the wrong
getter throws `std::invalid_argument` instead of applying an implicit conversion.

```cpp
mdbxc::MetadataTable metadata(conn, "articles_metadata");
metadata.set_string("embedding_model", "text-embedding-3-small");
metadata.set_uint32("dim", 1536);
metadata.set_schema_version(1);
```

- Type-specific `set_*` and `get_*` methods accept an optional `MDBX_txn*` and
  a `Transaction` overload.
- `get_*_or(key, fallback)` returns its fallback only when the key is absent;
  a stored type mismatch still fails closed.
- `set_schema_version`, `schema_version`, and `schema_version_or` use the
  fixed, reserved `schema_version` metadata key for a small collection-schema
  contract. Do not use that key for unrelated metadata.
- `erase(key)` removes one metadata value and reports whether it existed.

Use it for schema versions, model names, dimensions, migration state, and small
typed collection settings. Keep rich application documents or arbitrary JSON
payloads in a caller-owned record type or a dedicated higher-level store.

`KeyMultiValueTable<K, V>` is the multimap-like table. It stores multiple values
for the same key and preserves exact repeated `(key, value)` pairs.

Write methods:

- `insert(key, value)` always creates a separate stored pair.
- `insert(pair)` delegates to `insert(key, value)`.
- `append(container)` inserts every source pair.
- `reconcile(container)` synchronizes by pair multiplicity.
- `erase(key)` removes all values for a key.
- `erase(key, value)` removes all exact matching repeated pairs and returns the
  number removed.
- `clear()` removes all pairs.

Read/meta methods:

- `find(key)` returns `std::vector<ValueT>` in insertion order for that key.
- `range(from_key, to_key)` returns key-value pairs for all keys inside an
  inclusive key range using a cursor scan. It defaults to `std::multimap`; use
  `range_vector()` when every physical pair must remain a vector element.
- `range_values(from_key, to_key)` returns only values for the same range. It
  defaults to `std::vector`; use `range_values<std::set>()` when container
  semantics should deduplicate values.
- `contains(key)` checks whether any value exists for a key.
- `contains(key, value)` checks whether an exact pair exists.
- `count()` counts all stored pairs.
- `count(key)` counts values under one key.
- `count(key, value)` counts exact repeated pair instances.
- `retrieve_all()` defaults to `std::multimap<KeyT, ValueT>`.
- `retrieve_all_vector()` returns every physical pair as a vector element.

Restrictions and common mistakes:

- Identical repeats are intentional and visible in counts and vector retrieval.
- The internal storage adds a sequence prefix to duplicate value bytes. Public
  reads strip it before deserialization.
- Stored duplicate values include the sequence prefix and serialized payload.
  Large values may exceed MDBX_DUPSORT limits or the proactive
  `Config::max_dupsort_value_size` setting.
- `retrieve_all<std::map>()` is legal but loses data according to `std::map`
  unique-key insertion rules. Prefer the default `std::multimap` or
  `retrieve_all_vector()`.
- `reconcile()` avoids unnecessary writes, but it does not reorder existing
  matching records to match source iteration order.
- `range()` and `range_values()` follow MDBX key ordering before the requested
  output container applies its own ordering or deduplication rules.

Use it for:

- Event streams grouped by entity.
- Inverted indexes and non-unique secondary indexes.
- Histories where repeated identical values are significant.

Avoid it when:

- Only one current value per key matters. Use `KeyValueTable`.
- Exact repeat preservation is not needed and a unique set is enough. Consider
  `KeyTable` or `KeyValueTable` depending on shape.

## KeyOrderedMultiValueTable

`KeyOrderedMultiValueTable<K, V>` stores multiple values for the same key and
makes current append order part of the public contract. It uses an MDBX DUPSORT
table where duplicate values are stored as `big-endian-order || serialized-value`.
Public reads strip the order prefix and return only user values. The internal
order prefix is not a stable public record id and may be reused after deleting
the tail value for a key, deleting the key, or clearing the table.

`MDBX_DB_ACCEDE` is intended only for DBIs previously created with the same
`KeyOrderedMultiValueTable` storage contract. The wrapper validates persistent
MDBX flags and, for a non-empty `MDBX_INTEGERKEY` DBI, the physical key width.
No persistent format marker is stored yet, so the caller remains responsible
for ensuring that duplicate values use the `KeyOrderedMultiValueTable`
order-prefix format and the same key/value serialization contract.

Write methods:

- `append(key, value)` always creates a separate stored value after the
  currently last value for that key.
- `insert(key, value)` is an alias for `append(key, value)`.
- `append(vector<pair<K, V>>)` appends source pairs in vector iteration order.
- `replace_with(vector<pair<K, V>>)` clears the table and appends the source
  pairs in vector iteration order.
- `operator=(vector<pair<K, V>>)` delegates to `replace_with()`.
- `erase(key)` removes all values for a key.
- `erase(key, value)` removes all exact matching values under a key.
- `erase_at(key, index)` removes the zero-based value position under a key.
- `clear()` removes all pairs.

Read/meta methods:

- `find(key)` returns `std::vector<ValueT>` in current append order for that key.
- `range_vector(from_key, to_key)` returns pairs in MDBX key order and current
  per-key append order.
- `retrieve_all_vector()` returns every stored pair as a vector element.
- `contains()` and `count()` mirror the key and key-value helpers from
  `KeyMultiValueTable`.

Comparison with `KeyMultiValueTable`:

| Property | `KeyMultiValueTable` | `KeyOrderedMultiValueTable` |
| --- | --- | --- |
| Single insert | Adds one physical pair. | Appends one value to the current per-key sequence. |
| Bulk assignment | `reconcile()` treats pair multiplicity as state and keeps matching records. | `replace_with()` treats vector iteration order as state and rebuilds the table. |
| Repeated identical values | Preserved. | Preserved. |
| Internal sequence prefix | Hidden physical detail for duplicate preservation. | Hidden physical detail for current per-key presentation order. |
| Public order/id returned from append | None. | None. |
| Sync capture | Deferred. | Deferred. |

Use it for:

- Per-entity timelines.
- Ordered histories where repeated identical values are meaningful.
- Grouped append logs that need key-range scans and current per-key order.

Avoid it when:

- Only pair multiplicity matters. Use `KeyMultiValueTable`.
- One global sequence is enough. Use `SequenceTable`.
- Sync v0.1 replication is required. This wrapper intentionally emits no
  `ChangeOp` until its ordered multi-value sync contract is implemented and
  tested.

## AnyValueTable

`AnyValueTable<K>` stores one value per key, but the value type is selected by
the caller for each operation. It is best treated as a small heterogeneous
keyed store for settings and options, not as a replacement for a typed table or
a typed singleton record.

Write methods:

- `set<T>(key, value)` replaces the value for the key.
- `insert<T>(key, value)` writes only when the key is absent.
- `update<T>(key, fn, create_if_missing)` reads as `T`, applies `fn`, and stores
  the modified value.
- `erase(key)` removes the key and its stored value.

Read/meta methods:

- `get<T>(key)` returns the value or throws `std::out_of_range`.
- `find<T>(key)` returns `std::optional<T>` in C++17.
- `find_compat<T>(key)` is the C++11 pair-based lookup.
- `get_or<T>(key, fallback)` returns a fallback when missing.
- `contains(key)` checks key existence.
- `keys()` returns stored keys only.
- `set_type_tag_check(enabled)` toggles opt-in type-tag prefix validation.

Restrictions and common mistakes:

- Each key stores one value. Setting a new type under the same key replaces the
  old value bytes.
- There is no type-erased value enumeration API.
- Type-tag prefix checking is opt-in through `set_type_tag_check(true)` and is
  disabled by default for compatibility with existing raw records.
- Default type tags are implementation-defined. Durable schemas should
  specialize `AnyValueTypeTag<T>`.
- Raw records behave as type mismatches while tag checking is enabled.

Use it for:

- Small heterogeneous settings keyed by stable IDs, such as `"host"` as
  `std::string`, `"port"` as `int`, and `"enabled"` as `bool`.
- Feature flags, plugin/module options, and local preferences where a shared
  key namespace naturally contains different value types.
- Transitional or extensible option bags where adding a new key should not
  require changing a single aggregate type.

Avoid it when:

- The value schema is known and uniform. Use `KeyValueTable<K,V>`.
- The values together form one coherent config/state object. Use
  `ValueTable<AppConfig>` or another explicit aggregate type.
- Runtime type safety is required for an existing raw table. Enable type-tag
  checks only after planning how old raw records should be rewritten or handled.

## Method Stack For Implementers

Most table methods follow this stack:

```text
public method
  -> with_transaction(mode, optional MDBX_txn*)
    -> private db_* helper
      -> SerializeScratch + serialize_key/serialize_value
        -> MDBX C API call
          -> check_mdbx on raw return codes
```

When adding or changing behavior:

- Keep public overloads grouped together: `MDBX_txn*` first, `Transaction`
  overload beside it.
- Reuse existing private `db_*` helpers when possible.
- Handle expected `MDBX_NOTFOUND` and `MDBX_KEYEXIST` explicitly.
- Close cursors on all paths; use a guard/helper if cursor logic becomes more
  complex.
- Do not change serialized bytes without migration notes and compatibility
  tests.
- Keep docs, examples, and focused tests aligned with behavior changes.

## Testing Expectations

When table behavior changes, add focused tests for:

- Automatic transaction path.
- External `Transaction` overload path.
- Empty table behavior.
- Duplicate keys or duplicate pairs when relevant.
- `load()` into existing containers.
- `retrieve_all()` and vector retrieval where data loss is possible through
  container insertion rules.
- C++11 and C++17 build compatibility for public templates.

Documentation-only changes do not require builds, but run `git diff --check` on
changed files.
