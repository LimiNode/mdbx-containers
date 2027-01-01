# MDBX-Containers

<p align="center">
  <img src="docs/logo-1280x640.png" alt="MDBX Containers logo" width="640">
</p>

[![MIT License](https://img.shields.io/badge/license-MIT-green.svg)](LICENSE) ![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux%20%7C%20macOS-blue) ![C++ Standard](https://img.shields.io/badge/C++-11--17-orange) [![CI Windows](https://img.shields.io/github/actions/workflow/status/NewYaroslav/mdbx-containers/ci.yml?branch=main&label=Windows&logo=windows)](https://github.com/LimiNode/mdbx-containers/actions/workflows/ci.yml) [![CI Linux](https://img.shields.io/github/actions/workflow/status/NewYaroslav/mdbx-containers/ci.yml?branch=main&label=Linux&logo=linux)](https://github.com/LimiNode/mdbx-containers/actions/workflows/ci.yml) [![CI macOS](https://img.shields.io/github/actions/workflow/status/NewYaroslav/mdbx-containers/ci.yml?branch=main&label=macOS&logo=apple)](https://github.com/LimiNode/mdbx-containers/actions/workflows/ci.yml)

[Russian version](README-RU.md)

> **Development branch — 2.0.0-dev, not a release.** Use a reviewed commit
> of `main` for development and an exact tag on `stable` for releases.
> [Release documentation](https://liminode.github.io/mdbx-containers/) ·
> [Development documentation](https://liminode.github.io/mdbx-containers/dev/) ·
> [Package selection](guides/build-and-test.md#release-channels).
> Installed development packages require both `MDBXC_ALLOW_PRERELEASE=ON`
> and `mdbx_containers_DIR` with an unversioned `find_package`.
>
> **Before upgrading from 1.x:** even a read-only lookup can return another
> row. Matching DBI flags and a successful `open_existing` do not identify
> the key encoding. Do not write to an unverified store or replay its raw
> history. Keep a backup and follow the [numeric key guide](guides/numeric-key-compatibility.md).
> Rebuild all consumers together; recompiling does not convert the data.
> Assign `Config` options by name. Its 18 fields now end with
> `track_table_bindings` and `storage_mode`; older C++17 structured
> bindings have the wrong arity. Storage still defaults to `Unchecked`.

**mdbx-containers** is a lightweight header-only C++11/17 library that bridges [libmdbx](https://github.com/erthink/libmdbx) with familiar STL-style APIs. It persists key-value data in MDBX while providing high performance and transaction helpers.

> Note  
> This project values technical merit over personal views of its authors.  
> See [PHILOSOPHY.md](PHILOSOPHY.md) for details.

## ⚙️ Features

### 🧱 Table APIs
- `KeyValueTable<K, V>` is the main implemented table: one value per key with `insert`, `insert_or_assign`, `find`, `range`, `range_values`, `for_each_range`, `filter_range`, `lower_bound`, `upper_bound`, `range_reverse`, `erase_range`, `update`, `find_many`, `operator[]`, and related helpers.
- `HashedKeyValueStore<K, V, H, Layout>` stores one value per string or byte-vector key through a hash index and verifies original key bytes to handle collisions.
- `ValueTable<V>` stores one strongly typed singleton value per named table for metadata, module state, snapshots, and single-object configuration records.
- `AnyValueTable<K>` stores heterogeneous values by caller-selected type and supports typed `set`, `insert`, `get`, `find`, `get_or`, `update`, `contains`, `erase`, and `keys`.
- `KeyTable<K>` stores unique keys with a `std::set`-like API: `insert`, `contains`, `range`, `for_each_range`, `filter_range`, `lower_bound`, `upper_bound`, `range_reverse`, `erase_range`, `clear`, `load`, `reconcile`, and related helpers.
- `KeyMultiValueTable<K, V>` stores multiple values per key with a `std::multimap`-like API, streaming and materialized key-range scans, reverse scans, range erasure, and repeated identical `(key, value)` pair preservation.
- `KeyOrderedMultiValueTable<K, V>` stores multiple values per key where current append order is part of the API; repeated identical values stay visible and `find(key)` returns values in order.
- `SequenceTable<ValueT>` stores values by stable uint64_t id with append-only semantics and sparse index support. Append returns a stable id; erase does not reindex following records.
- `TableSequence` reserves positive, per-table uint64_t identifiers in a caller-owned MDBX transaction without storing a value. Allocations commit or roll back with that transaction.
- `AnyValueTable` type-tag prefix verification is opt-in via `set_type_tag_check(true)` and is disabled by default for compatibility with existing raw records.
- `VectorStore` is an MVP embedded vector store for local RAG: persistent MDBX
  storage with an exact in-memory `FlatVectorIndex`.

### 🔁 Serialization
- Automatic serialization of trivially copyable types.
- Custom types via `to_bytes()` / `from_bytes()`.
- Supports nested STL containers like `std::vector` or `std::list`.

### 🔒 Transactions and Threads
- RAII transactions (`Transaction`).
- Thread-bound automatic and manual transaction reuse.
- Use one shared `Connection` per MDBX environment, with at most one active
  transaction per thread.
- To commit new `KeyValueTable` names and initial rows together, use
  [`create_only` and then `open_existing`](guides/table-api-guide.md#atomic-setup-and-strict-reopen).
- To [page through one byte prefix](guides/table-api-guide.md#paginating-a-byte-prefix)
  on a string map opened with `open_existing`, resume with
  `scan_prefix(prefix, last_key, budget, visit, txn, false, true)`.
  Pass the full physical key. Checking the boundary costs one probe but
  no records or bytes from the next prefix.
- A fixed, committed map or set may be shared only for the
  [qualified operations and conditions](guides/table-api-guide.md#sharing-a-committed-table).
  Otherwise prefer per-thread wrappers or external synchronization.
- Do not share `Transaction`, raw `MDBX_txn*`, or MDBX cursors across threads.
- Caller-supplied `Transaction` / raw `MDBX_txn*` handles must also belong to
  the same MDBX environment as the table or sync engine that receives them.
  Foreign-environment handles are rejected with `std::invalid_argument` before
  the wrapper uses DBI handles.
- Treat `configure()`, `connect()`, `disconnect()`, and `Connection`
  destruction as lifecycle operations outside concurrent table activity.
- Use `shutdown()` to request a coordinated stop: it rejects new transactions,
  waits for open transaction handles to close on their owning threads, then
  disconnects. Use `shutdown_for(timeout)` when the caller needs a bounded wait.
- Use `disconnect()` only after all transactions/cursors are already gone; it
  fails with `MDBX_BUSY` instead of aborting transactions from other threads.
- After reconnect, [open fresh tables](guides/table-api-guide.md#storage-lifetime)
  and recreate their `TableSequence` objects. Reusing the same `Connection`
  does not revive old DBIs or completed writer guards.
- This follows MDBX `mdbx_txn_begin()` and `mdbx_env_close_ex()` rules:
  [Transactions](https://libmdbx.dqdkfa.ru/group__c__transactions.html) and
  [Opening & Closing](https://libmdbx.dqdkfa.ru/group__c__opening.html).

### 🔄 Sync Replication
- Experimental sync is opt-in: define `MDBXC_SYNC_ENABLED=1` before including
  `mdbx_containers/sync.hpp`.
- v0.1 captures normal write paths for `KeyValueTable`, `KeyTable`,
  `ValueTable`, and `SequenceTable`; `VectorStore` is replicated indirectly
  through its internal `SequenceTable` and `KeyValueTable` members. It also
  provides an opt-in schema-v1 `VectorStoreLogicalAdapter` for add, erase, and
  clear across the four collection DBIs with explicit record ids. Raw and
  logical modes require a leader/follower or otherwise externally serialized
  writer per collection; neither provides multi-writer conflict resolution.
- `AnyValueTable`, `KeyMultiValueTable`, `KeyOrderedMultiValueTable`, and
  `HashedKeyValueStore` are not raw-replicated in v0.1.
  `KeyMultiValueTableLogicalAdapter` provides opt-in unordered multiset
  capture under one writer or causally serialized updates. Schema v1 supports
  `insert`, version-neutral batch `append()`, key erase, all-matching-value
  erase, and clear; schema v2 adds exact-one erase and `reconcile()`; schema v3
  adds bounded typed `erase_range()` expanded into exact key erasures.
  `KeyOrderedMultiValueTableLogicalAdapter` provides schema-v1 append-only
  ordered delivery for one authoritative origin. Its schema-v2 destructive
  adapter adds persistent element identities, exact erasure, bounded selector
  erasure, clear, and single-origin `replace_with()`. Direct logical frames and
  unordered delivery remain rejected for ordered tables. `AnyValueTable` and
  `HashedKeyValueStore` still need type-tag and hash-index identity designs.
- Application CRUD code does not need per-method sync wrappers for supported
  tables. Attach `ThreadLocalChangeAccumulator` to the writing `Connection`;
  use `SyncCaptureScope` for bounded write phases, or the lower-level
  `attach_sync_capture()` / `detach_sync_capture()` pair for a deliberately
  long-lived application capture lifecycle. Nested capture scopes must end in
  strict LIFO order; do not change the connection capture sink directly while a
  scope is active. Committed standalone writes become standalone sync batches,
  while an explicit transaction spanning several supported tables becomes one
  atomic local batch. Read/search calls are not captured. A separate
  `SyncWorker` plus an `ISyncPeer` transport moves committed batches between
  nodes.
- `ConflictPolicy::LastWriterWins` has a narrow source-version-wins path for
  mutable `KeyValueTable` registers. Use `VersionedKeyValueTable` for point
  `insert_or_assign` and `erase`, providing a non-empty canonical source
  version for each operation. Construction durably registers that DBI; every
  replica must register the same table before receiving its batches. Registered
  DBIs reject direct raw writes, clear, bulk, and range mutations. Normal raw
  DBIs can coexist on the same engine. The version is sync metadata; durable
  sidecars retain versioned tombstones and registrations. Full snapshots may
  cover raw-only manifests, never a registered DBI. See [deployment patterns](docs/sync-deployment-patterns.md).
- When sync capture is attached, mutating supported table calls must use
  connection-managed transactions (`mdbx_containers::Transaction` or
  `Connection::begin()` / `commit()`). Caller-created raw writable
  `MDBX_txn*` handles cannot run the capture pre-commit hook and are rejected
  before mutation. Caller-created raw read-only transactions remain valid for
  read/search snapshot operations. Any exception from capture recording or
  flushing makes that transaction rollback-only; retrying `commit()` is
  rejected.
- Raw catch-up uses retained changelog replay. If a receiver needs history that
  has been pruned, it receives `SnapshotRequired`. `SyncWorker` can opt into a
  fresh-replica `CompleteUserDatabase` snapshot fallback; `ManifestOnly` is a
  manual physical replacement mode and never advances the global raw cursor.
  A complete raw snapshot is rejected when the source has persistent logical
  sync state, because it cannot safely recover logical delivery metadata.
- `SyncEngine` exposes pull/push/apply primitives and
  `register_logical_schema()` for committed logical schema marker setup, plus
  `migrate_logical_schema()` for explicit marker replacement after exact
  preflight.
  `KeyValueTableLogicalAdapter`, `KeyTableLogicalAdapter`, and
  `VectorStoreLogicalAdapter` are concrete logical adapter helpers for explicit
  `SyncEngine::apply_logical_changes()` or lower-level
  `LogicalTableRegistry::preflight_then_apply()` calls. Their
  payload codecs are separate from physical table storage and are selected
  through explicit codec tags such as `KeyValueLogicalInt64Codec<long>` and
  `KeyValueLogicalStringCodec<std::string>`. Codec tags are part of the
  logical schema contract; changing them requires a new schema id, or an
  explicit schema-marker migration. A plain `register_logical_schema()` call
  still rejects a changed `schema_version` under an already registered schema
  id. `apply_logical_changes()` re-checks the persistent marker for each
  schema before adapter preflight, so a stale in-memory adapter cannot apply
  after marker migration. Integer payloads are encoded little-endian. Incoming
  logical apply suppresses local raw capture for the affected transaction. This
  is still an explicit engine apply path; the transport pull/push pipeline
  remains raw-DBI only.
  `DirectSyncPeer` provides in-process sync for tests and examples,
  `HttpSyncPeer` defines an HTTP-shaped
  adapter seam, `WebSocketSyncPeer` defines a binary message seam, and
  `SyncWorker` is the background polling driver. `mdbx_containers/sync/transport.hpp`
  is the transport-layer umbrella. Optional ready-made Simple-Web
  HTTP/WebSocket binding headers live under
  `mdbx_containers/sync/transports/simple_web/`, and the optional Kurlyk/libcurl
  HTTP client binding lives under `mdbx_containers/sync/transports/kurlyk/`.
  `MDBXC_SIMPLE_WEB_HTTP_TRANSPORT`,
  `MDBXC_SIMPLE_WEB_WEBSOCKET_TRANSPORT`, and `MDBXC_KURLYK_HTTP_TRANSPORT`
  enable those dependency targets. Concrete backend targets define
  `MDBXC_HAS_SIMPLE_WEB_HTTP_TRANSPORT`,
  `MDBXC_HAS_SIMPLE_WEB_WEBSOCKET_TRANSPORT`, or
  `MDBXC_HAS_KURLYK_HTTP_TRANSPORT` for conditional backend includes.
  Installed packages also export CMake provider functions for these ready-made
  transport targets.
  Start with the [sync architecture map](guides/sync-architecture.md), then
  the human-facing [sync overview](docs/sync.md), use the
  [sync use-case guide](docs/sync-use-cases.md) to select a supported data
  model, and use the
  [deployment-pattern guide](docs/sync-deployment-patterns.md) to select a
  multi-origin data model, the [logical and ordered sync guide](docs/sync-logical.md),
  or the [recovery and full snapshot guide](docs/sync-recovery.md) for those paths.
  See [sync transport production notes](guides/sync-transport-production.md)
  for TLS/WSS, token rotation, graceful shutdown, structured logging, and
  offline dependency guidance. See the
  [sync table coverage matrix](guides/sync-table-coverage.md) for the current
  wrapper support status, and the
  [sync v0.1 readiness checklist](guides/sync-v0.1-readiness.md) for release
  readiness and deferred work.
  Socket-backed examples use those bindings instead of reimplementing the
  transport in each file. Specialized table wire formats remain deferred.
  HTTP auth, remote-address checks, and rate-limit headers live in
  adapter-local policy context, not inside sync DTOs.
  See
  `include/mdbx_containers/sync/DESIGN.md`.

### 🗄️ Structure & Configuration
- Multiple logical tables inside one MDBX file.
- Flexible configuration: `read_only`, `writemap_mode`, `readahead`, `no_subdir`, `sync_durable`, `max_readers`, `max_dbs`, `relative_to_exe`.
- In `read_only` mode, table wrappers open existing DBIs with a read-only
  transaction and ignore `MDBX_CREATE`; writes still fail through MDBX.
- See `docs/configuration.dox` for details.

### 🧰 Compatibility
- Header-only usage.
- The core's only third-party dependency is [libmdbx](https://github.com/erthink/libmdbx).
- Requires C++11 or later.
- **Windows (MSVC)**: not supported yet. Use MinGW-w64 (GCC) or Clang on Windows.

## 🛠️ Installation

1. Copy the `include/` directory into your project or add this repository as a submodule.
2. Ensure `libmdbx` is available to your build system. Set
   `MDBXC_DEPS_MODE=BUNDLED` to use the bundled submodule at
   `external/libmdbx`, or use `SYSTEM`/`AUTO` for an installed package. When
   this project is added as a subproject, an existing parent-provided
   `mdbx::mdbx`, `mdbx::mdbx-static`, `libmdbx::mdbx`, or
   `libmdbx::mdbx-static` target is reused before package, submodule, or
   FetchContent lookup. Parent-provided targets take precedence over
   `MDBXC_DEPS_MODE`, including `BUNDLED`.
3. Use a C++11 (or later) compiler.

On Windows, manual builds that open a connection must also link the system
`bcrypt` library, even with Sync disabled: catalog initialization needs it.
The CMake target supplies this dependency automatically; see
[build and test](guides/build-and-test.md#cmake-options).

### Build with CMake

```bash
cmake -S . -B build \
    -DMDBXC_DEPS_MODE=BUNDLED \
    -DMDBXC_BUILD_TESTS=ON \
    -DMDBXC_BUILD_EXAMPLES=ON \
    -DMDBXC_USE_ASAN=ON \
    -DCMAKE_CXX_STANDARD=17
cmake --build build
ctest --test-dir build --output-on-failure
```

> **Warning**
> Compile every translation unit that uses mdbx-containers with the same C++
> language standard, structure packing, and feature macro configuration. Mixing
> C++11 and C++17 builds, or changing ABI-impacting defines between files, can
> lead to ODR violations and undefined behavior.

Windows users can run the provided `.bat` scripts such as `build-mingw-17-examples.bat`, `build-mingw-17-tests.bat`, or `build-mingw-11-tests.bat`.

## 🧪 Usage Examples

**Open once, transact per unit of work.** In a service, put environment
and table setup outside request handlers. Keep one shared `Connection` per
environment and reuse table wrappers, normally one per worker. Passing
`Config` to each table tries to open another connection. Ordinary table
constructors run their own transactions, so call them **before** starting
a read or write transaction.

For an atomic update or a consistent snapshot, pass one RAII guard to all
participating tables. See the [example](examples/single_transaction_demo.cpp)
and [lifetime guide](guides/table-api-guide.md#storage-lifetime).

### Checked storage (experimental)

For one existing map open the verified format first. This example requires an
already initialized store. It never creates a file, registers a missing map,
or retries in a weaker mode, even with default connection settings.

```cpp
#include <mdbx_containers/KeyValueTable.hpp>

using Orders = mdbxc::KeyValueTable<std::int32_t, std::uint32_t>;

int main() {
    mdbxc::Config config;
    config.pathname = "orders.mdbx";
    config.read_only = true;
    auto orders = Orders::open_checked_existing(config, "orders");
    return orders.contains(42) ? 0 : 1;
}
```

Run [checked_map_attach](examples/checked_map_attach.cpp) with `init orders.mdbx`
on a new path, then `read orders.mdbx` to repeat just the verified read.
For several maps, use one Checked connection and `open_existing` for all
required names in one reader. Verify application metadata before serving
requests. Matching a physical format alone does not establish ownership.

| Environment | Checked attach, read-only or writable | Explicit writable initialization |
| --- | --- | --- |
| Missing path or empty unmarked environment | Refuse | Only with explicit new-store intent |
| Marked and compatible | Open existing names only | Refuse |
| Marked, only MXCT present | No application map to attach | Resume via Checked and `create_only` only with independent evidence of interrupted setup |
| Partially populated application schema | Reject the incomplete set; never repair missing names | Refuse |
| Nonempty unmarked, damaged, or incompatible | Refuse; investigate an offline copy | Refuse |

Initialization is never read-only. Complete the application schema in one
writer. The single-map helper checks **only the requested map**, not the
completeness of an application schema. It rejects `InitializeEmpty`.

The default `StorageMode::Unchecked` does **not** make unmarked databases
safe to upgrade. Never try it as a fallback after a failed checked open.
For a new, empty store set `config.storage_mode = mdbxc::StorageMode::InitializeEmpty;`
once. For subsequent opens, including read-only, use `mdbxc::StorageMode::Checked`.
On an open connection, `connect(config)` ignores other settings but rejects
a different storage mode with `MDBX_INCOMPATIBLE`. After initialization the
active mode is `Checked`. Use a new connection to change storage policy.
This exclusive profile admits supported `KeyValueTable` maps and `ValueTable`
singletons and reserves one extra DBI. Sync and other families are not
supported. A singleton and a general map are **not** interchangeable even when
both use `uint32_t` keys. Use `ValueTable::create_only` in the same writer as
the maps and `ValueTable::open_existing` in their reader. Supported byte
vectors and strings share the same octet encoding. For custom payloads,
pre-encode to bytes in an `EncodedMapOptions` map and supply an application
codec ID and revision. Never infer a codec from a struct size or DBI flags.
Use `inspect_checked_inventory(txn)` to distinguish registered maps (including
empty maps) from internal named DBIs in that snapshot. It does not enumerate
tables or identify the owner of an application's schema; it refuses Unchecked.
`catalog_entries` still counts physical MainDB entries, and
`named_table_count(txn)` still counts all named DBIs. Neither reports free slots.
Reserve one named DBI for MXCT in `Config::max_dbs`. Check the effective
`page_size` and `max_key_bytes` with `inspect_environment(txn)`, not the
requested geometry, especially after reopening a file.
Opening is not permission to create or repair an application schema. Have an
explicit intent to create on new storage, attach to a verified complete schema,
or resume creation for a known interrupted initialization with no user maps.
Check the names and profile in a managed transaction; never repair a partial
schema automatically.
See [checked map setup](guides/table-api-guide.md#checked-map-setup).

### Basic key-value table

The following legacy example uses Unchecked storage. Run it on a separate,
disposable path, never on a database of unknown provenance.

```cpp
#include <mdbx_containers/KeyValueTable.hpp>
#include <iostream>
#include <map>

int main() {
    mdbxc::Config config;
    config.pathname = "example.mdbx";
    config.max_dbs = 4;

    auto conn = mdbxc::Connection::create(config);
    mdbxc::KeyValueTable<int, std::string> table(conn, "my_map");

    table.insert_or_assign(1, "Hello");
    table.insert_or_assign(2, "World");

    std::map<int, std::string> result;
    table.load(result);

    for (const auto& pair : result)
        std::cout << pair.first << ": " << pair.second << "\n";

    return 0;
}
```

For `KeyValueTable` and both `HashedKeyValueStore` layouts, converting
`table[key]` to a value reads an existing row without opening a writer.
After a miss, the writer rechecks the key: a concurrent insertion wins,
otherwise the default is inserted. An active transaction is reused; a
reader cannot create a missing key. Assignment still replaces the value.
Use `find` for a non-mutating lookup.

### Range scans

`range()` follows the same container style as `retrieve_all()` and `operator()()`:
`KeyTable` defaults to `std::set`, `KeyValueTable` defaults to `std::map`, and
`KeyMultiValueTable` defaults to `std::multimap`. Use `range<std::vector>()`
for ordered key or key-value results in `KeyTable` and `KeyValueTable`; use
`range_vector()` when every physical `KeyMultiValueTable` pair must remain
visible as a vector element. `range_values()` defaults to `std::vector` and can
also target containers such as `std::set`.

```cpp
auto by_key = table.range(10, 20);
auto ordered_pairs = table.range<std::vector>(10, 20);
auto unique_values = table.range_values<std::set>(10, 20);
```

Ordered key-based tables also provide `for_each_range()` for streaming scans,
`filter_range()` as a thin collecting helper, `lower_bound()`/`upper_bound()`,
`first()`/`last()`, `min_key()`/`max_key()`, `range_reverse()`,
`contains_range()`, `count_range()`, and `erase_range()`.

### Embedded vector store

`VectorStore` persists embeddings, text, and metadata in MDBX tables and rebuilds
an exact RAM index on open. It is intended as a local RAG MVP: search is exact
`O(N * dim)`, all embeddings are loaded into RAM, and ANN/HNSW, metadata
filtering, and generated embeddings are out of scope.
Collection names are validated, not rewritten: use non-empty names containing
only ASCII letters, digits, `_`, and `-`.

Sync currently replays this store's four internal DBIs as raw physical changes.
Use the same collection name and compatible embedding codec on every replica.
The vector metric is local query configuration; configure the same metric on
every replica when search rankings must match. A collection has one
authoritative writer, or the application must serialize all writers externally:
local `add()` allocates ids from local
state and does not provide cross-node identity allocation or conflict
resolution. The opt-in `VectorStoreLogicalAdapter` uses explicit ids and
atomically applies add, erase, and clear across all four collection DBIs. Erase
retains the id marker as allocation high-water, while clear resets all four
DBIs. Incoming logical adds validate their embedding dimension before mutation.
It is an application-owned logical recipe, not a distributed allocator or
automatic transport path.

```cpp
#include <mdbx_containers/vector.hpp>
#include <iostream>

mdbxc::Config cfg;
cfg.pathname = "rag.mdbx";
cfg.max_dbs = 8;

mdbxc::VectorStore store(cfg, "docs");

mdbxc::Embedding e1;
e1.dim = 3;
e1.values = {1.0f, 0.0f, 0.0f};

uint64_t id = store.add(e1, "Hello world", "{\"source\":\"test\"}");

mdbxc::Embedding query;
query.dim = 3;
query.values = {1.0f, 0.1f, 0.0f};

auto results = store.search(query, 5);
for (const auto& r : results) {
    std::cout << r.id << " " << r.score << " " << r.text << "\n";
}
```

### Descriptor-driven vector collection

`VectorCollection` is a separate persistent foundation for vector backends
that need application-owned stable record ids. Its descriptor is stored on
first open and must match exactly on every subsequent open before vector
records are opened or mutated. It includes dimension, metric, normalization,
vector codec, signature encoder, and block-layout versions. Record ids are
non-empty opaque `std::string` byte sequences, including embedded NUL bytes.
Version 1 stores only the `raw-f32`/`1` vector codec, `none`/`1` signature
encoder, and block layout version `1`. `normalization` records pipeline
provenance and does not transform stored values.

This collection currently provides durable insert-or-replace, read, erase, and
count operations only. It has no RAM index, exact-search API, ANN backend, or
logical-sync adapter yet. `VectorStore` remains unchanged as the supported
embedded exact-search MVP.

```cpp
mdbxc::VectorCollectionDescriptor descriptor;
descriptor.collection_id = "knowledge-v1";
descriptor.dimension = 3;
descriptor.metric = mdbxc::VectorMetric::COSINE;
descriptor.normalization = mdbxc::VectorNormalization::None;
descriptor.vector_codec_id = "raw-f32";
descriptor.vector_codec_version = 1;
descriptor.signature_encoder_id = "none";
descriptor.signature_encoder_version = 1;
descriptor.block_layout_version = 1;

mdbxc::VectorCollection collection(cfg, descriptor);
collection.insert_or_assign("document:42", e1);
```

### Hash-indexed key-value store

```cpp
#include <mdbx_containers/HashedKeyValueStore.hpp>

// LargeValues layout uses two DBIs: one hash index and one record table.
mdbxc::Config config;
config.pathname = "hashed.mdbx";
config.max_dbs = 4;

auto conn = mdbxc::Connection::create(config);
mdbxc::HashedKeyValueStore<std::string, std::string> cache(conn, "cache");

cache.insert_or_assign("url:https://example.test", "queued");
std::string state = cache.at("url:https://example.test");
```

For `SmallValues`, a duplicate includes an 8-byte key length, the key and
the serialized value. For `LargeValues`, a new index entry needs an 8-byte
ordinal. Both must fit any positive `Config::max_dupsort_value_size`; native
size limits apply even with that cap disabled. A size check precedes the
first change to each row. If a hashed call fails **after** it has changed
anything (including earlier rows in `append` or `reconcile`), its writer can
no longer commit. Roll back the entire borrowed writer before retrying;
automatic transactions roll back on failure.

### Key-only table

```cpp
#include <mdbx_containers/KeyTable.hpp>
#include <set>

mdbxc::KeyTable<std::string> keys(conn, "tags");
keys.insert("active");
keys.insert("archived");

std::set<std::string> restored = keys.retrieve_all();
```

### Single-value table

```cpp
#include <mdbx_containers/ValueTable.hpp>

struct AppState {
    int schema_version = 1;
    int active_profiles = 0;

    std::vector<uint8_t> to_bytes() const;
    static AppState from_bytes(const void* data, size_t size);
};

mdbxc::ValueTable<AppState> state(conn, "app_state");
state.set(AppState{});

AppState loaded = state.get_or(AppState{});
```

### Multi-value table

```cpp
#include <mdbx_containers/KeyMultiValueTable.hpp>

mdbxc::KeyMultiValueTable<int, std::string> events(conn, "events");
events.insert(7, "created");
events.insert(7, "created"); // exact repeats are preserved
events.insert(7, "sent");

std::vector<std::string> values = events.find(7);
```

### Ordered multi-value table

```cpp
#include <mdbx_containers/KeyOrderedMultiValueTable.hpp>

mdbxc::KeyOrderedMultiValueTable<int, std::string> timeline(conn, "timeline");
timeline.append(7, "created");
timeline.append(7, "created"); // exact repeats are preserved
timeline.append(7, "sent");

std::vector<std::string> ordered_values = timeline.find(7);
```

### One RAII transaction across tables

```cpp
mdbxc::Config config;
config.pathname = "txn.mdbx";
auto conn = mdbxc::Connection::create(config);
mdbxc::KeyValueTable<int, std::string> table(conn, "demo");
mdbxc::ValueTable<int> schema(conn, "schema");

auto txn = conn->transaction(mdbxc::TransactionMode::WRITABLE);
table.insert_or_assign(10, "ten", txn);
schema.set(1, txn);
txn.commit();
```

Pass the guard itself, not `txn.handle()`. Ordinary table overloads taking
`const Transaction&` require an active transaction on this connection and
thread, writable for mutations. They throw `std::invalid_argument` for an
invalid guard instead of selecting another transaction. Bounded reads report
`ReadStatus::InvalidTransaction`. A successful `begin()` starts a new
activation after commit or rollback; it does not revive borrowed data.

### Closing a connection

Use `disconnect()` for a clean lifecycle where all transactions and cursors are
already gone:

```cpp
{
    mdbxc::KeyValueTable<int, std::string> table(conn, "items");
    table.insert_or_assign(1, "done");
}
conn->disconnect();
```

Use `shutdown()` when worker threads may still be finishing their current
transaction. It rejects new transactions, waits for open transaction handles,
and then disconnects:

```cpp
stop_requested.store(true);
conn->shutdown();
worker.join();
```

Use `shutdown_for(timeout)` when service stop must be bounded:

```cpp
if (!conn->shutdown_for(std::chrono::seconds(2))) {
    request_worker_stop();
    worker.join();
    conn->shutdown();
}
```

See `examples/connection_shutdown_example.cpp` for a complete runnable example.

### Custom struct serialization

```cpp
struct MyData {
    int id;
    double value;

    std::vector<uint8_t> to_bytes() const {
        std::vector<uint8_t> bytes(sizeof(MyData));
        std::memcpy(bytes.data(), this, sizeof(MyData));
        return bytes;
    }

    static MyData from_bytes(const void* data, size_t size) {
        MyData out{};
        std::memcpy(&out, data, sizeof(MyData));
        return out;
    }
};

mdbxc::KeyValueTable<int, MyData> table(conn, "my_data");
table.insert_or_assign(42, MyData{42, 3.14});
```

## 📚 Documentation

- See the `examples/` directory for more examples. Sync topology examples are
  summarized in `examples/README-sync.md`.
- Sync benchmark commands and CSV notes are in `benchmarks/README-sync.md`.
- API and architecture information lives in the Doxygen source pages under `docs/*.dox`.
- Documentation can be generated with Doxygen; generated `docs/html/` and `docs/latex/` output should not be edited manually.

## 📄 License

This project is licensed under the MIT License.

It can bundle [libmdbx](https://github.com/erthink/libmdbx) from `external/libmdbx`, released under the Apache License 2.0. See `docs/libmdbx.LICENSE` for details.
