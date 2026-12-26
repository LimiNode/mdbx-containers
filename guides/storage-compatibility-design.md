# Storage compatibility contract v2 — design for review

[Русская версия](storage-compatibility-design-RU.md)

**Proposal, not a feature or an upgrade guarantee.** No descriptor store,
new flag, table format, sync record or protocol is shipped by this design.
The example uses today's API. A future major version should make checked
access the ordinary typed path; the public API, bootstrap encoding, limits,
version negotiation and rollout still need approval.

## What must be proved

A native open, comparator provenance, matching widths, a successful decode,
or even a byte-exact round trip cannot identify intent. Old signed zero
can address the modern minimum. A delete carries no replacement value to
inspect. See the [numeric matrix](numeric-key-compatibility.md) and current
[strict map checks](../include/mdbx_containers/detail/KeyValueAccess.ipp).
Preserve the current ranks, range order and physical widths: small integers
and float use 4 bytes, double 8, with `MDBX_INTEGERKEY`. Wide 128-bit keys
use 16 ordered bytes without this flag. Rejecting invalid ranks is useful
but cannot detect two valid, incompatible interpretations.

| Independent question | Evidence required |
| --- | --- |
| Table format: what do these bytes mean? | Versioned canonical descriptor of the key, value, comparator and duplicate layouts, including the allowed domains. |
| Table identity: whose history is it? | Persistent incarnation and format revision within a database lineage. Make replica correspondence explicit, not equality of local DBI numbers. |
| Application schema: which tables belong together? | Optional application-owned manifest, expected descriptors and migration policy. Applications can enforce a fixed set; the library must allow incremental addition of named tables. |

For a given name, clear preserves identity; drop retires it. Recreating
the same name, even with an identical format, needs a fresh identity.
Do not recycle a published ID on restart, rollback, restore or counter wrap. Keep a
retirement boundary or require a new lineage on restore. Identical names,
`db_id`, native handles, process-local connection generations, library and
wire versions are not substitutes. Bind an upstream incarnation to exactly
one admitted local incarnation for that stream. Never infer this mapping
from an incoming name; provision it explicitly or via a verified baseline.
Cross-incarnation or ambiguous history stops for rebootstrap. This does
not add replicated DDL or a distributed identity service.

## Descriptor and bootstrap

- Compare bounded, versioned canonical bytes exactly at first. Specify byte
  order, widths, sign and float transforms, domain (including code units),
  persistent flags, key and duplicate comparator semantics, duplicate
  framing/order, sequence semantics, value framing, codec IDs and revisions.
  Include component versions and auxiliary DBIs for multi-DBI layouts.
  Name the table kind; the same flags need not imply the same layout.
- Use explicit portable codecs or precisely constrain ABI and domain on
  both sides (e.g. LP64 versus LLP64 `long`, `wchar_t`, native vectors).
  Enforce a restricted domain at all writes and imports. Unknown comparators,
  custom codecs without stable contracts, missing revisions, ambiguous
  aliases and unsupported representations fail closed. No process addresses,
  `typeid` guesses or sample-based detection. A digest may accelerate lookup,
  not replace exact comparison or local authorization.
- Give the evidence store a **fixed independent bootstrap**: exact name,
  bytewise keys, magic and version, fixed-endian bounded fields and lengths,
  exact table-name bytes, incarnation, revision and canonical descriptor.
  Separate current mappings, retired identities and immutable revisions.
  Reject duplicate names/fields, unknown versions/required fields, invalid
  counts, overflow and trailing data before allocating or trusting input.
  Never recursively register the evidence store itself.
- A reserved-name collision, damaged bootstrap, DBI without its record or
  record without its DBI is a diagnostic, not permission to repair, overwrite
  or silently downgrade. Inventory existing environments first. Preserve
  the catalog in physical backups; a filtered restore must re-establish
  provenance. A read-only open must not create even a system DBI.

## Admission and dynamic growth

| Request in the proposed checked mode | Required outcome |
| --- | --- |
| New table | In one managed writer, prove absence of DBI **and** association, create DBI(s), allocate an incarnation, record the descriptor, initialize seeds/indexes and commit. Publish bindings only after commit. |
| Known, existing | In one snapshot, compare the local expectation, stored identity/descriptor, actual persistent flags and proven comparators **before** typed access. Fail on any disagreement, including on an empty DBI. |
| Existing, unmarked, independently known compatible | Explicit operator adoption, not implicit on open. No row rewrite required if the proof covers all data. |
| Unknown or incompatible | Reject, including an empty pre-existing DBI. Permit explicitly isolated unmanaged access for inspection or export, never fallback during checked open or replication. Known incompatible data must be migrated. |

Recheck absence and all expectations **inside** the writer, not only in a
preceding reader. Concurrent creators serialize through MDBX; a loser
must reopen and verify the committed result or report a conflict, not
overwrite it. Preserve create-only versus open-existing semantics. On any
failure abort the writer including side records and seeds. With a caller's
transaction, require explicit abort on error or enforce abort-only semantics;
throwing alone does not roll back an externally owned transaction. Readers
see the previous or complete new state, never a partial profile.

Adoption is an exclusive, auditable operation on a backed-up store. Require
trusted creation and writer history (codec/revision, ABI, comparator, all
auxiliary tables and mixed-version writes), an explicit expected inventory
for the adopted group and verification of physical invariants. A scan can
**disprove**, not prove, provenance. If there is doubt, stop. Record the
source of the assertion; atomically add associations only where absent.
An exact retry is idempotent, a different claim is a conflict. Do not
retroactively label old changes or silently reuse replication progress.
Prove their original revision separately or start a new baseline. A
trusted local manifest is not permission to accept a peer's different data.

### What can already be done

On a fresh environment the following C++11/17 fragment uses existing
`KeyValueTable` primitives. The strings are illustrative application data,
**not** the proposed library encoding. The caller owns a long-lived
`std::shared_ptr<mdbxc::Connection> conn`.

```cpp
using Formats = mdbxc::KeyValueTable<std::string, std::string>;
using Rows = mdbxc::KeyValueTable<std::uint32_t, std::uint32_t>;
{
    auto w = conn->transaction();
    Formats::create_only(conn, "app_formats", w, {{"rows", "app.rows.v1"}});
    Rows::create_only(conn, "rows", w, {{0, 42}});
    w.commit();
}
auto r = conn->transaction(mdbxc::TransactionMode::READ_ONLY);
auto formats = Formats::open_existing(conn, "app_formats", r);
if (formats.at("rows", r) != "app.rows.v1") throw std::runtime_error("format");
auto rows = Rows::open_existing(conn, "rows", r);
r.commit();
// Reuse the committed bindings in later transactions.
```

Later add a new named map and insert its record through the already open
`formats` in the same writer. Check the insert result; abort on conflict.
This proves dynamic registration, **not** automatic protection of unrelated
wrappers or raw apply. An already open `MetadataTable` can also participate;
its constructor does not join that writer.

## Where evidence lives and what it costs

| Alternative | Useful property | Constraint |
| --- | --- | --- |
| One library-owned side DBI per environment (recommended for review) | Same MDBX transaction as the data, stable local trust boundary and common checks across wrappers and sync. | One extra slot in `max_dbs` (plan for full environments), fixed bootstrap, collision handling, backup/restore. Exclude from user capture, user inventory, replacement and ordinary opens. |
| Pre-opened `MetadataTable` | Typed setters/getters accept an explicit writer/reader. Can reuse an existing application DBI. | Tagged payload, name/key ownership and initialization order. Ordinary metadata is replicated user data, not an independent authorization source. |
| Application-owned string map | Atomic bootstrap with seeds today, no mandatory global schema, optional grouping. | Needs explicit admission everywhere. An ordinary map can make a fresh target nonempty or itself be replaced. |
| External manifest or process cache | Good for local expectations and diagnostics. | A file or RAM change cannot commit atomically with MDBX. Neither proves which writes occurred nor survives all restore scenarios. |

**Local measurements, not a forecast of the implementation.** [Harness](../benchmarks/format_admission_benchmark.cpp)
and [P10/median/P90 by metric](../benchmarks/format-admission-x64.csv).
Pairs below are median **ns** Linux (WSL2) / Windows (MinGW), one x86-64
host (Xeon E5-2696 v3), GCC 15.2, C++17 `-O3 -DNDEBUG`, libmdbx 0.13.12, sync compiled in,
no capture. The native surrogate uses direct byte comparisons inside
managed transactions, not a registry. Map insert checks absence; native
and metadata use upsert on fresh keys. RAM is populated from process
constants and deliberately lacks durable proof.

| Operation | No evidence | Side DBI | Metadata | App map | RAM |
| --- | ---: | ---: | ---: | ---: | ---: |
| Register one descriptor, excluding commit | — | 356 / 334 | 1077 / 1202 | 1038 / 1017 | 281 / 425 |
| Check a descriptor | — | 115 / 114 | 266 / 352 | 262 / 338 | 43 / 54 |
| Check + one point read | 137 / 170 | 254 / 267 | 367 / 502 | 373 / 485 | 181 / 225 |
| Check + one upsert | 760 / 758 | 893 / 926 | 1021 / 1102 | 1027 / 1086 | 790 / 818 |
| Check once + 32 reads, including reader | 4310 / 5206 | 4536 / 5546 | 4578 / 5631 | 4722 / 5227 | 4380 / 5349 |

Build with `-DMDBXC_BUILD_BENCHMARKS=ON`, target `format_admission_benchmark`.
Run the executable twice, each time **in a new empty directory**. It leaves
test files there. Each run rotates five modes, discards one warm-up round,
then measures 11 fresh environments per mode. Aggregate 22 per-round means
per cell (middle pair averaged; P10/P90 use ranks 3/20, one-based).
Each has 32 seeded maps, 128-byte descriptors, one writer for
creation and registration, 8192 hot operations, batches of 32 on the same
row. Updates roll back. Registration excludes creating the evidence DBI;
reopen, first binding, rebind, write batches and commit are separate CSV
metrics. No parsing, peer checks, parallel contention or cold-cache claim.
The spread overlaps for batches; do not rank small differences or infer
durability cost from these noisy commits.

Baseline reopen alone was about 6.7 / 12.2 **ms**, first binding plus row
read 4.5 / 7.7 **µs** per map, reused point read 142 / 165 **ns**.
Keep long-lived environments and open DBIs. Check on binding and once per
distinct table/revision at an atomic boundary, not by opening a DBI on each
request. Cache an immutable proof only within its environment generation,
incarnation, revision, comparator binding and valid snapshot lifetime.
An older reader must not use a newer catalog view. Invalidate on close,
rebind, replacement or schema transition; if cross-process changes cannot
be excluded, recheck under the transaction or require an exclusive transition.
Do not poll the full catalog, add a global mutex or share cursors/scratch.
Internal transactions must participate in connection admission and tracking
or have independently proven ownership. Pre-open stable tables; when needed
coordinate catalog changes while native concurrency observations are reviewed.
This is operational caution, not a ban on dynamic growth.

## Raw history and replication: fail before publication

This is a proposed change to admission, not a description of safeguards
already present. Current qualification deliberately violates the
[matching-codec prerequisite](sync-table-coverage.md). In one negative
control a captured `uint32_t(0)` put overwrote `int32_t` minimum. A delete
then removed that row. Scoped replication preserved unrelated data but
made the same mistake inside its scope. Neither successful replay nor
transactional atomicity proves compatibility.

1. **At capture**, bind each affected DBI to its committed incarnation and
   immutable format revision in the same writer as the data and history.
   Keep the canonical descriptors inline or via immutable, resolvable
   references. Retain them as long as any log entry, retry, scope, snapshot
   or staging area can still refer to them. Never stamp old history with
   the current catalog at pull time. Missing historical evidence requires
   a proved legacy import or a fresh baseline.
2. **At transfer**, send an unambiguous bounded association for every
   referenced table. Bind it to the database, stream/scope, origin and
   sequence or snapshot tail. Version the durable log, batch and transport
   contracts where required. Negotiate support explicitly. Reject unknown
   peers, missing/extra/conflicting entries and unsupported versions in
   checked mode. A compatible wire envelope, transport authentication or
   an incoming metadata row does not grant local schema authority. A
   standalone decoded batch must face the same checks as a network push.
3. **At apply**, in the actual writer, validate all tables and operations
   of the atomic unit before its first mutation, including creates, missing
   targets, clears, delete-only and duplicate operations, versioned data
   and auxiliary stores. Resolve the local expected format and identity
   independently, validate flags, comparators and encoded domains. Admit
   auto-creation only against an explicit local expectation; create and
   register atomically. Keep each preflighted handle across clear and
   delete-last. A missing table does not authorize an arbitrary deletion.
4. **On rejection**, no user mutation, catalog association, receiver-mode
   claim, progress (global or scoped), replay marker, success notification
   or acknowledgment of that unit. Return a specific incompatibility
   distinct from a retryable gap. Reject stale epochs before duplicate
   suppression; an exact retry in the right stream stays idempotent.
   Commit accepted data and progress together; acknowledge only after
   durable success. Do not equate transport receipt with apply.

| Entry point | Boundary to preserve |
| --- | --- |
| [Global engine](../include/mdbx_containers/sync/engine/SyncEngine.hpp): pull, worker pages, push, direct `apply_batch` / `apply_batch_ex` | Common preflight, including the versioned path. Preserve the existing all-or-nothing push transaction across batches; preflight its entire write set. Check the single batch in the external writer too. Direct apply currently opens meta and applied stores before gap detection: on an uninitialized DB even a gap can leave two system DBIs **if the caller commits**. Use non-creating checks before bootstrap or require prior explicit initialization. Always abort an external writer on apply failure; never commit for the caller. |
| [Selective](sync-selective-replication-design.md) registration, scoped log, pull/push and retries | Bind the scope descriptor and its stream to the exact member identities and formats. Validate only member DBIs, never unrelated local tables. Preserve complete scoped transaction boundaries, scoped progress and receiver-mode isolation; do not filter a global batch. Do not turn a missing baseline into an implicit snapshot. |
| Snapshot export, direct chunk import, worker fallback, retry and receiver resume | Freeze descriptors with the source snapshot and its tail. Bind session, continuations and durable staging to exactly this manifest. Check local expectations before accepting the baseline, validate chunks, bound staged data, and recheck all dependencies in the final writer. Incompatible, stale or invalid sessions cannot publish or acknowledge; discard invalid staging, not live tables. A transient transfer failure is different. |
| `ManifestOnly` | Validate only the entire declared replacement scope, including empty members. Replace atomically and never advance global progress. |
| `CompleteUserDatabase` | Preserve fresh-target requirements. Include every user DBI, even empty ones, not reserved metadata. A pre-existing nonempty application map counts as user data. An imported map cannot authorize itself. Publish verified association, all data and initial cursor together. |
| Logical-aware recovery with a physical component | Verify the physical part too; preserve combined publication with logical baseline, markers, frontiers and pending state. No new logical resume, conflict policy, or support for currently excluded table kinds. |

**Historical flags:** the current missing-`MDBX_INTEGERKEY` accommodation
is not format evidence. A bytewise delete of `"ABCD"` can hit unsigned
1145258561 on little-endian. Allow an omitted flag only for an explicitly
proved historical profile with identical intended comparator, domain,
width and codecs, and an independently known target. Otherwise reject;
never infer it from four or eight bytes. No generic exception for old wire
versions or silent downgrade to unmanaged mode.

## Heterogeneous values

Use [`AnyValueTypeTag<T>`](../include/mdbx_containers/AnyValueTable.hpp)
for the declared tag, **not** as a second format detector. Specify one
raw or tagged policy per checked DBI, framing revision and an application
mapping of stable tag to exact payload codec/version. A raw heterogeneous
table needs trusted key-to-type information. The default `typeid` spelling
is not durable. Stable custom tags still need canonical payloads. Do not
try both decoders, mix modes or infer legacy data from a magic prefix.
[Both readings can succeed](../tests/any_value_table_test.cpp). Old raw
values may still work in raw mode with identical codecs; requesting tagged
access can reject them or misinterpret a coincidental frame. Old raw
readers need not understand new frames. No typed heterogeneous sync
capture is implied; it remains deferred.

In an x86-64 little-endian frame-transfer probe (not sync), GCC 15.2 on
Linux and MinGW and Clang 22 with a MinGW target agreed on the default
`vector<long>` tag. The Linux vector `{1,2}` became `{1,0,2,0}` on Windows;
the reverse sample became `{8589934593}`. The frames still re-encoded
identically. MSVC 19.44 rejected that default tag. Reusing the same custom
tag for `vector<unsigned long>` with different widths reproduced the wrong
values even there. Fixed-width `uint32_t` vectors and a binary string
worked on these hosts. The four frames also matched in both directions
between the [first tagged revision](https://github.com/LimiNode/mdbx-containers/commit/8c898a83c18f70b2da8224a4d511976a2020dad7)
(C++11) and #366 (C++17) on each host separately. Changing the libstdc++
dual ABI changed the RTTI name for `std::string`, not the frame with an
explicit application string tag. The v1.0.1 release predates this contract.
This is not a portable ABI guarantee. Require
same-version and cross-version, compiler, application build and ABI
fixtures, including explicit aliases and negative controls.

## Migration and decisions before implementation

1. Freeze writers and capture; make a verified backup. Inventory DBIs,
   hidden dependencies, old codecs and ABI, all writers and history.
   Reject ambiguous mixed stores. Prove compatibility and adopt, or
   export offline using the original ABI and the actual historical
   **key** decoder over native cursor bytes. Neither known-key lookups
   nor the historical value-based `db_load()` enumerate keys reliably.
2. Build a separate target. Rebuild indexes, duplicate order, sequences
   and metadata deliberately. Check every key and value, counts, order,
   bounds and lookup semantics after reopen. Stop on collisions (including
   signed zeros), NaNs, out-of-domain values, unknown tags and duplicates
   requiring an application decision. Do not repair in place. Start new
   history unless correspondence is proved; retain the source for rollback.
3. Before coding, review the bootstrap name/encoding, DBI budget, adoption
   authority, identity mapping, upgrade/downgrade and peer negotiation.
   Agree which table families can meet checked defaults and how native
   escape hatches are isolated. A bypassing writer voids managed guarantees.
   No global manager, schema freeze, automatic migration or release here.

Acceptance must cover atomic bootstrap and growth, abort and competing
creators, read-only and old snapshots, unchanged checked reopen, missing,
damaged and conflicting evidence, adoption retry, clear versus recreate
and stale cache. Repeat same-name/matching-flag mismatches for put,
delete, duplicates, versioned data, mixed-table and multi-batch requests,
scoped replay with unrelated DBIs, direct apply, historical flags and both
snapshot modes including empty tables, staged restart and final recheck.
Assert data, associations, progress, durable replay state, callbacks and
acks after reopen; include compatible controls. Repeat across supported
ABIs, installed C++11/17 consumers and libmdbx versions before any RC.
