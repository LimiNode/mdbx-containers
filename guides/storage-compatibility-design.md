# Storage compatibility contract v2 — design for review

[Русская версия](storage-compatibility-design-RU.md)

**Design for review, not an upgrade guarantee.** This document changes
no code. Separate the development implementations from longer-term gates:

- The [descriptor](storage-descriptor-v1.md) is not admission. Opt-in,
  exclusive Checked storage in the review stack validates a limited set of
  local maps; [#405](https://github.com/LimiNode/mdbx-containers/pull/405)
  adds byte vectors and singletons. The default is still Unchecked.
- Checked **does not enable Sync**. The raw admission requirements below
  remain proposals. The experimental MXVO/1 profile instead uses separate
  environments, one externally appointed writer and an independent witness.
  Its verified prefix is not a general raw or selective recovery guarantee.
- Do not infer identity or history from flags, a cloned epoch or a valid
  read. Stop on uncertain provenance. Any new default, broader support or
  production handover policy requires an explicit release decision.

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
| Table identity: which incarnation? | Persistent incarnation and format revision within a database lineage. Make replica correspondence explicit, not equality of local DBI numbers. |
| Replication history: is this a continuation? | Admitted stream and verifiable common prefix at the committed position. Two copies can have identical table identities. |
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

Review the [first map descriptor](storage-descriptor-v1.md) separately.
Phase A is a pure description and validation proposal. Phase B must cover
the private catalog, incarnation, checked binding and abort together.
Raw stream admission, snapshot publication and offline migration each need
separate qualification; no earlier phase provides end-to-end protection.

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

### Who may create a missing target?

Keep three inputs separate. A local expectation describes what the
application accepts (it need not materialize a DBI). A catalog record
attests to one existing local incarnation. Source evidence describes one
historical change or baseline, **never** the authority to create or replace.

| DBI / active record | Checked decision |
| --- | --- |
| Neither | Only a locally authorized create can proceed. For raw bootstrap also require an admitted stream, compatible source evidence and explicit source-to-local mapping. |
| DBI only | Unmarked, not a fresh target. Require explicit adoption or migration. |
| Record only | Orphan. Stop even if a peer could supply the missing rows. |
| Both | Verify all applicable inputs and the actual binding. Never create over them. |

At nonzero progress a previously bound but missing target is not new,
even if both objects disappeared. Retain the stream's associations.
Admit a genuinely new member of a global stream only at a proven first
introduction with local permission; never infer that from a delete,
a clear or lack of rows. A new selective member requires a new scope.
An expected format alone cannot authorize a scope, snapshot or replacement.
If the necessary evidence is unavailable, stop for verified bootstrap.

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

### Catalog ownership and lifetime

Propose **one private, sync-independent DBI**, not one per table and not
a mandatory create on connection open. Reserve one additional handle in
`max_dbs` for checked access, besides user and optional stores. Inventory
counts do not guarantee a free handle. If open/create reports
`MDBX_DBS_FULL`, abort the group, report capacity and require a planned
reopen with an adequate budget. Never evict a live handle or retry unchecked.
A missing catalog on read-only open is not an invitation to initialize it.

| Existing mechanism | Keep there, not in the physical catalog |
| --- | --- |
| [LogicalDbiBindingStore](../include/mdbx_containers/sync/logical/stores/LogicalDbiBindingStore.hpp) | DBI to destination and logical schema reference for capture. |
| [SchemaRegistryStore](../include/mdbx_containers/sync/logical/stores/SchemaRegistryStore.hpp) | Logical schema kind/version, owned DBIs and ordered origin. |
| [VersionedDbiStore](../include/mdbx_containers/sync/stores/VersionedDbiStore.hpp) | Name-only LWW opt-in. The identity index owns winners and tombstones. |
| [VectorCollectionDescriptor](../include/mdbx_containers/vector/VectorCollectionDescriptor.hpp) | Collection dimensions, metric, normalization, codec and layout contract. |

Reuse register-or-verify and bounded encoding patterns, not the stores
as a dependency of core tables. Validate both layers where applicable.
On recreation, never inherit a name-based marker, sidecar, logical binding
or scope. Retire affected associations atomically or reject the operation
until their owner can perform a coordinated cutover. No automatic purge
of historical evidence. Disabling sync cannot authorize such a replacement.

- Reuse the [connection binding lifecycle](../include/mdbx_containers/common/Connection.ipp)
  for pending creation, publication and abort. Today `Binding` is non-owning
  comparator provenance, not durable identity. Optional `track_table_bindings`
  is not a safety switch. Even a repeat `bind_table` may open by name;
  do not call it on every CRUD operation.
- On first use of a table within an admitted transaction verify the
  expected descriptor against that snapshot. Reuse for the same binding,
  incarnation, revision and managed activation only. Check ownership and
  [activation](implementation-notes.md#transactions); neither a raw pointer
  nor a snapshot number suffices. Reset/renew loses the proof. Invalidate
  affected proofs on catalog edits **inside** a writer too. No scan of
  untouched DBIs on begin. For raw replay check the full atomic unit first.
- A borrowed transaction may use checked access only when its live
  activation, owner and environment are verified by the managed path.
  An arbitrary `MDBX_txn*` proves none of these. Reject it in checked
  mode; never fall back to a second transaction or an unchecked overload.
- Ship managed create with incarnation allocation and rollback from day
  one. Clear preserves the mapping. A destructive drop closes a handle:
  block new uses, drain affected wrappers, transactions and cursors and
  coordinate native close with other writers. Retire bindings even if a
  handle was invalidated before a failed commit; verify the rolled-back
  catalog and reopen before reuse. Until coordinated drop exists, reject
  it in checked mode. This restriction is not needed for adding a new DBI.
- A native drop/recreate can leave a perfectly matching stale catalog
  entry. No check by name or flags can prove otherwise. Require exclusive
  maintenance across participants, stop capture and workers, drain users,
  invalidate handles and requalify affected data and history before
  re-entry. Unmanaged inspection/export must remain explicit and isolated;
  unmanaged writes void guarantees until requalification.

### Phase B: proposed checked-open contract

**Design only.** Phase A answers “what would this process write?”.
B must answer “who established that this DBI uses it?” before the first
read, not just before a write. In a separate Linux x86-64 upgrade probe
(C++11/17, writer v1.0.1 with libmdbx 0.13.7 or 0.13.12; reader
`579c4c76` with 0.13.12), an `int32_t → uint32_t` map stored
`0 → 111, INT32_MIN → 222`. Both a plain read and
`open_existing` + `find_bounded` returned **222, 111** in a read-only
environment. Both bounded requests completed. This is a negative control,
not a claim about all old stores. Reproduce in separate processes with
copies of the same file and check that read-only access leaves it unchanged.

#### Candidate catalog v1

One reserved named DBI `_mdbxc_formats`, flags zero, proven built-in
forward byte order, no duplicates. Budget **one** additional DBI, including
with sync off. Bind once during exclusive checked connect. Create only
on explicit empty initialization or verified offline adoption. No user
binding, capture, raw replacement or recursive registration of the catalog.
A raw peer cannot supply or rewrite this evidence.

All numbers below are unsigned big-endian. Hex literals are octets.
`name` is the exact nonempty DBI name, no NUL or reserved prefix, no
normalization. Allow only lengths representable by u32 and the native name,
catalog key and record limits, checked **before** mutation. Using the name
alone as the mapping key avoids adding bytes to a maximum-length name.

| Key | Exact value |
| --- | --- |
| `00` | ASCII `MXCT`, `01`, 16-byte nonzero lineage, u64 last allocated ID (initially zero); 29 bytes. |
| `name` | u64 active ID, u32 current revision; 12 bytes. |
| `00 01` + u64 ID + u32 revision | u32 name length, name, optional 24-byte application contract below, then exactly 20 bytes of [MXFD v1](storage-descriptor-v1.md). Immutable. |
| `00 02` + u64 ID | Reserved for retirement. Any such record is incompatible with the first slice. |
| `00 03` | Offline v1.0.1 adoption only: ASCII `MXA`, `01`, ABI byte (1/2 = little LP64/LLP64; 3/4 = big LP64/LLP64), 1–255 non-NUL bytes referencing the external audit. |

The lineage is local to a store, not a sync origin. Generate it once from
the OS on explicit initialization; refuse failure or known reuse. Allocate
`last + 1` under the writer, never wrap, never overwrite a history record.
Revision 1 is the only supported revision here; changing a format requires
a new incarnation. A never-published aborted allocation may be retried.
After restore, use an old lineage only with proof that no published
allocation or retirement was lost; otherwise require a new verified lineage
and replication baseline. A copied catalog cannot provide this proof.

Bound lengths before addition, access or allocation. Reject bad magic,
unknown versions, malformed or trailing bytes, ID zero or above the header
limit, a missing or misnamed revision, conflicting retirement or invalid
MXFD. At exclusive enrollment/restore audit **all** records, mappings and
DBIs in both directions, including duplicate claims, holes and unknown
record types. Ordinary access checks the referenced chain, not every
other DBI. This guards managed transitions, not arbitrary native edits.

#### Entry points and atomicity

- Use the existing `KeyValueTable<K,V>` constructors, `open_existing` and
  `create_only` as the **target** ordinary checked API for the supported
  map subset. Check both constructor paths **before** the base can
  open/create unconditionally. `MDBX_CREATE` allows creation on verified
  absence only. No fallback through flags, `MDBX_DB_ACCEDE`, custom order,
  missing MXFD or disabled tracking. Unsupported layouts require a separate
  explicit unmanaged path; do not silently select it by template type.
  Do not flip defaults in A or claim coverage of other table families.
- **Registration protects the physical DBI, not just the registering type.**
  On an otherwise fresh database created by the same version,
  `KeyValueTable<int32_t,uint32_t>` can store `0 → 111, INT32_MIN → 222`.
  Today `KeyValueTable<uint32_t,uint32_t>::open_existing` accepts that DBI
  and reads 222 at zero, and this map or `KeyTable<uint32_t>` can erase
  the signed minimum. `track_table_bindings` does not prevent this. This
  is a mismatched user-selected representation, not a change to the codec
  or a requirement to stop using `MDBX_INTEGERKEY`.
- In B, **every library-managed access** to a registered DBI needs matching
  evidence for its family, descriptor and incarnation; a wrapper without
  a supported expectation must refuse (`MDBX_INCOMPATIBLE`, with context).
  Check regardless of `track_table_bindings`, including a cached wrapper
  first bound before enrollment, read-only opens, managed/raw signatures,
  auto/thread-bound/caller writers and readers, and companion DBIs such as
  an index or sequence. Check exact names (reject NUL and reserved names
  before using C-string opens). Do not rely solely on a constructor or
  `bind_table`: ordinary opens can bypass tracking and cached handles can
  be used without opening again. Validate every referenced DBI without
  scanning unrelated tables. Unmanaged inspection/export is separate;
  native handles, old binaries and native operations in user-defined
  wrappers are not enforceable. Require exclusive participation for a
  registered store: no writers bypassing the catalog and no downgrade in
  place. Clear/drop, including indirect DBI replacement, are not exemptions.
- Distinguish missing, already present, unmarked, damaged, incompatible,
  unsupported and capacity errors. No callback, decoding, row probe,
  mutation or “empty result” on failed admission. Metadata lookups do not
  spend the caller's row budget. An existing unmarked **empty** DBI is
  still unmarked. Structural mismatch is not a cache miss.
- First creation requires a verifiably fresh environment under exclusive
  initialization or explicit inventory of an existing one. Never rebuild a
  missing catalog implicitly. Reject a reserved-name collision, including
  an empty DBI. Do not silently adopt unrelated tables when adding one.
  Allow offline adoption only with the independent evidence above; retain
  its audit record outside the DB, tied to lineage, ID and revision. If
  evidence is insufficient, export with the historical codec into a new
  environment. A backup or a successful scan alone is not evidence.
- In one managed writer recheck the name and catalog, reserve the ID,
  create the DBI, insert revision and association without overwrite,
  update the header and initialize seeds. Use pending bindings and publish
  only after successful native commit. On any failure abort the internal
  writer or enforce [abort-only](../include/mdbx_containers/common/Transaction.ipp)
  on the caller's active writer, as in [create_only](../include/mdbx_containers/detail/KeyValueAccess.ipp).
  Failure to mark must itself prevent commit. Never commit for the caller.
- On first access per managed activation compare the expected descriptor,
  stored revision, binding identity and native flags/order in **that same
  snapshot**. Start without a cross-transaction cache. A reused proof must
  also match owner, environment generation, activation and the transaction's
  catalog change counter. Reset, renew, abort, move to a new activation or
  rebind cannot carry proof across that boundary. Invalidate affected
  proofs on writer edits. Old readers cannot use a later binding.
  Clear retains identity. Until coordinated retirement exists, refuse drop,
  native replacement and in-place format change.
- Do not let a checked table enter an unqualified raw capture, replay or
  snapshot path. A local marker does not bind historical bytes. Either
  qualify those paths separately or reject the combination, including
  direct apply, before data or progress changes. Merely switching capture
  off does not authorize an unchecked writer.

#### Equivalent physical representatives: a separate write policy

An identical codec is necessary but not sufficient when a custom comparator
equates different byte strings. The current native and raw experiments use
`long-key` and `left-key`: an equal-length upsert can retain the first
name locally while capture uses the second name. A bytewise receiver can
acknowledge a second row or a missed delete. Different-length equivalents
can additionally trigger a native assertion with an equal-length value.
These are different from a fork and from numeric domain disagreement.

A candidate local policy is to preserve the first stored representative
until deletion. In the actual writer, use `mdbx_get_ex` and copy the returned
key before mutation; use those same owned bytes for the write and capture.
Do not pass a mapped key to a mutation and later read it for capture.
For a missing key use the requested bytes. For a known built-in order keep
the existing fast path: recorded, still-valid comparator provenance, not
DBI flags or `mdbx_get_keycmp(flags)`, which returns a default comparator.

This needs one qualified mutation helper for point, byte, bulk and
reconcile paths, not only a patch to `insert_or_assign`. Retain no-op
semantics for failed insert/replace/delete and discard capture on rollback.
A bulk operation must resolve after earlier changes in its writer.
An `update` callback may throw or alter the row; either revalidate its
representative after the callback or separately approve a non-reentrant
contract. A pre-callback lookup alone is not sufficient proof.

The copied-key experiment shows a useful control, not support for unlike
comparators on peers. Preserve the prerequisite of compatible order and
domains, including comparison-equal keys and future inserts; a matching ACK
does not prove it. MXFD v1 does not describe custom order. For the first
enabled B slice, rejecting sync on registered environments is an acceptable
explicit boundary until all apply/export/import paths are qualified.
Check ongoing sessions and resumed staging, not only engine creation;
reject before optional stores, data, progress or notifications change.
Do not silently omit a registered user DBI from a complete snapshot.
No native dependency, write policy or wire change is implemented here.

#### First B implementation and acceptance gates

One opt-in review unit, separate from the descriptor and comparator PRs.
This specification does not enable checked access on its own.

- `Config::storage_mode` is `StorageMode::Unchecked` for existing callers
  in this development slice. Check for the reserved catalog at connect and
  refuse marked stores even in read-only mode. **Unmarked 1.x files are
  still unsafe here.** Do not change defaults without qualifying every
  supported family, upgrading users and reviewing the migration path.
- `InitializeEmpty` requires a writable empty MainDB, no existing catalog
  and exclusive ownership. Initialize the catalog atomically. After success
  the saved mode becomes `Checked`; reopening with `connect()` does not
  initialize again. On a live connection `connect()` is a no-op, as is
  `connect(config)` with the effective mode: no settings are reapplied.
  Any other explicit mode, including `InitializeEmpty`, must fail with
  `MDBX_INCOMPATIBLE` without changing the environment, configuration or
  bindings. Use a new connection to change storage policy.
  `Checked` requires an existing store with
  the catalog and exclusively audits the complete inventory once at open.
  No application rows in MainDB, no other metadata, unregistered tables,
  missing IDs or retirement records. Opening a checked store cannot create
  a missing file. Serialize configuration changes, connect and close while
  setup owns a private, unpublished environment. Do not hold the admission
  mutex over acquisition of a native writer: an ordinary writer may take
  that mutex at commit. Only publish under the mutex after the setup guard
  has ended. Failure closes the private environment and wakes lifecycle
  waiters; no other transaction can enter during setup.
- A checked singleton is a distinct MXFD kind. Use `ValueTable::create_only`
  and `open_existing` in the same schema writer and reader as the maps.
  It consumes one user slot, even without a value. Include one additional
  catalog DBI for the entire environment. Check expected names, profiles,
  inventory **and** application metadata before serving reads. An empty
  catalog after an interruption is not proof of a new application.
- Every map or singleton operation validates the association in its managed snapshot
  (including raw signatures passed that exact managed handle). Other native
  handles are outside the contract. No global CRUD mutex, second open of
  the DBI per operation or catalog scan at transaction start. A typed
  constructor or strict open with the wrong descriptor fails, even when
  names, flags and counts match. Families without a descriptor must refuse.
  No native drop/recreate, closing handles, uncoordinated native access,
  old process, mixed writers, or registration while other handles are
  alive. An out-of-band same-name replacement can be indistinguishable.
- For application-owned canonical **binary** encodings only, use
  `KeyValueTable<std::string,std::string,EncodedMapOptions<Hi,Lo,Rev>>`.
  Any supported byte vector may replace either string as a pre-encoded
  octet sequence. Require checked mode and a bytewise octet/octet MXFD plus **exactly**
  ASCII `MXC`, `01`, two big-endian u64 halves of a nonzero stable ID
  and a nonzero u32 revision. Prefix the MXFD so truncation cannot be
  mistaken for an ordinary string/string record. No prefix is never
  a wildcard. The ID names the whole agreement: key/value encoding,
  domains, comparison and evolution. The application owns the encoders,
  validation, stable assignment and revision changes. This is not a
  registration mechanism for arbitrary C++ layouts or custom comparators.
- `Connection::adopt_v101_copy` is for an offline disposable **copy**,
  durable and writable with `Checked`, same ABI and native byte order.
  Accept only v1.0.1 built-in unsigned fixed-width 32/64 → unsigned 32
  maps, no additional DBIs. Require a `V101Inventory` from trusted history:
  ABI, immutable unique evidence reference, ordered list of tables and
  all expected key/value pairs in ascending key order. Check actual DBIs,
  flags, widths, order, counts and bytes in one exclusive writer. Record
  a new lineage, one ID per table in list order and the evidence reference.
  A retry must match all of it and all rows. Never infer unsigned intent
  from bytes or treat a reference as proof. Keep the audit and original
  outside the copy; pre-adoption backup is the rollback path.
- For all other legacy formats **no automatic admission**. Follow the
  offline export rules below. No reuse of sync progress, and no propagation
  of local MXCT records. In this slice checked environments refuse engine
  creation, capture, versioned writes and raw replication. Refuse direct
  logical map preflight and apply before decoding (including registry
  calls), capture sessions and suppression scopes. Building a payload
  alone is not permission to apply it. The current
  unchecked wire cannot establish peer codec, table ID or history. Do not
  present the future protocol below as implemented.

The implementation fixture `tests/storage_checked_open` requires an
installed package. Run C++11/17 with Sync both on/off, both binding modes,
three incompatible entry points × four operations (48 refusals before
access), plus eight compatible controls. Separate negative observation
(`REQUIRE_CHECKED_OPEN=OFF`, `OBSERVE_UNCHECKED_ALIAS=ON`) is **not**
acceptance. With `TAG_ROOT`, `TAG_NATIVE_INCLUDE` and `TAG_NATIVE_LIBRARY`
also run the v1.0.1 / libmdbx 0.13.7 writer in its own process. Test
partial registration and commit failures, malformed records, exhaustion,
competing creators, read-only, cached handles, stale snapshots, unsupported
wrappers, restart, clear and identity isolation. Development only until
these gates, the supported defaults and the rollout policy are qualified.

### Admission cost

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

### Can an incremental receiver resume after a restore?

An origin needs one continuous history, not just one writer at a time.
A physical backup copies its identifiers, catalog, cursors and log. A
snapshot session ID identifies a transfer, not the history being resumed.
Do not rotate identities on ordinary restart. Do not start a restored copy
as the old origin merely because the previous process stopped.

[Standalone experiment](../tests/sync_history/history.cpp), current raw
protocols: copy A to B after `7=11` at sequence 1. Publish `7=22` in A2
and `7=99` in B2; B3 adds `9=33`. Separate receivers cover the direct
duplicate, the overlap and each pull route. A and B are never open
together. A position in an OK response is a cursor, not a receipt for
specific bytes.

| Receiver after A2 | Global raw | Selective raw |
| --- | --- | --- |
| Pull B1 / B2 | Both succeed, empty | Retryable gap / empty success |
| Push B2 or B[2,3] | Skips B2; applies B3 if present | Rejects entire push: incoming B2 differs from retained A2 |
| First contact with B at B3, or retry after B1/B2 | Applies only B3 | Applies only B3 |

In the last case both modes persist `7=22, 9=33`, cursor 3, unlike either
source at that point. With first contact at B3 even the scoped receiver
gets no warning. Now give A the same third change, then add `10=44` only
in B4. The single-batch push messages for A3 and B3 are byte-identical.
A new receiver at A3 accepts B[3,4] in **both** modes and keeps the
wrong value of 7 for B.
Replaying only the last batch cannot prove a common prefix.

To reproduce with installed packages from the revision under test:

```sh
cmake -S tests/sync_history -B tmp/history17 -DCMAKE_CXX_STANDARD=17 \
  -DCMAKE_PREFIX_PATH=/opt/libmdbx -Dmdbx_containers_DIR=/opt/containers/lib/cmake/mdbx_containers \
  -DOBSERVE_V1_FORK=ON
cmake --build tmp/history17
ctest --test-dir tmp/history17 --output-on-failure -V
```

Repeat in a separate build for C++11. By default only the continuous
control runs: retire A at the copy boundary, continue B, replay exactly,
restart and converge. The opt-in observation asserts today's **unsafe**
results on disposable data, not acceptance for a fix. Both cases use
`backup_to` (normal and compact), real capture, direct peers and read-only
reopen. CTest leaves unique fixtures under the build directory.
For an installed development package requiring prerelease consent,
also pass `-DMDBXC_ALLOW_PRERELEASE=ON`.

**Proposed admission rules, not present today:**

- For an ordinary restart or verified handover, preserve the stream and
  continue from the receiver's committed prefix. Fence the old writer and
  account for all published progress before promoting a copy. For a known
  fork, rollback past published state or uncertain provenance, stop
  incremental delivery. Explicitly retire the old line and bootstrap a
  new one from a verified baseline; never relabel existing data or reset
  just a cursor. Changing `NodeId` is not a bootstrap operation.
- To detect an unannounced fork, compare durable evidence covering the
  prefix **through the receiver's position**, not just the tip or an epoch
  copied with the DB. Bind it to the database, origin, global stream or
  immutable scope and sequence, and to the preceding baseline and changes.
  Global progress is per origin, not transport peer. Scoped progress is
  independent. A source behind a cursor cannot attest that prefix; pause
  that route without rewinding or declaring convergence. A lagging peer
  alone is not proof of a fork.
- Validate even empty pages, overlapping pushes, exact retries, direct
  apply and the first `seq+1` after restart. A read-only check can confirm
  an empty page for one snapshot. For a write, recheck and extend the
  prefix in the same writer as apply and progress, not against a stale
  request cursor. Acknowledge only committed evidence. A duplicate below
  the cursor needs proof for its own position, not just a higher cursor.
  A mismatch fails before deduplication or publication; missing evidence
  after pruning needs verified bootstrap, not a new unanchored prefix.
  Keep a verifiable boundary through retention, snapshot export, staging
  and final import.
- Require the control above to converge and the divergent routes to stop
  without mixed data or advanced progress, even after reopening. Test a
  duplicate before and after pruning, two unrelated global origins and
  disjoint scopes. Preserve untouched streams and the rejection rules below.
  Detecting a coordinated rollback of all copies and all evidence is
  outside this model. No protocol encoding or external witness is selected.

#### Which continuity evidence would be enough?

For the separate [MXVO/1 experiment](https://github.com/LimiNode/mdbx-containers/pull/392),
an independent authority retains the ordered bytes and durable receiver
floors. A verified common prefix and the permitted read lag are separate
conditions. A receipt belongs to a specific attempt and endpoint session.
In the [handover exercise](https://github.com/LimiNode/mdbx-containers/pull/406),
reconcile every acknowledged and outstanding commit, stop the old participants
and revoke the old term before appointing another writer. Rebuild and verify
the application off-line on new paths. Do not copy the witness or promote a
file. An unreconciled asynchronous suffix is at risk; no automatic election
or zero RPO is promised. These are not safeguards in the raw protocols.

Keep the existing continuous-writer prerequisite while evaluating these
alternatives. A changed epoch can **reject** a known replacement; a
matching, copied epoch cannot prove continuity. Comparing a single retained
batch also fails the identical-third-change control.

A candidate for a future protocol is a committed baseline identity plus
ordered prefix checkpoints per origin and immutable stream/scope. Extend
the proof over the previous checkpoint and the complete canonical atomic
change, including the table identities and revisions in effect **then**.
Compare at the receiver's exact boundary. If checkpoints are sparse,
reconstruct from a trusted common anchor and the intervening ordered
changes; never round progress up or down. Retain the floor checkpoint
with its history references before pruning. If the required interval is
gone, stop for a verified baseline. Never splice in a global checkpoint
for a scoped stream, or certify an entire logical-aware publication from
its raw subset. This option needs durable state on both sides, versioned
negotiation and failure tests; no new wire field is assumed here.

Until that exists, require an operationally fenced handover with evidence
covering published progress, or rebootstrap. Treat an unverified restore
as unsupported for incremental continuation. Keep this release decision
independent of the local checked-open work.

### From capture to publication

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

Keep the framing choice immutable per incarnation. Extend an explicit,
separately versioned tag map by appending new tags, not by changing a
published tag or requiring a closed world at creation. Register the mapping
before or atomically with the first write using it. Retain prior revisions
for old readers and history. Unknown or conflicting mappings reject typed
access to that value; no fallback to raw. This is a future contract, not
a change to today's per-wrapper switch.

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
ABIs, installed C++11/17 consumers and libmdbx versions before an RC
claiming these paths. Explicitly exclude unqualified paths; do not
introduce checked defaults or new storage rules between the RC and
stable without a new candidate and fresh qualification.
