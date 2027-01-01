# Numeric keys across the v1.0.1 boundary

**Do not open an unverified old DB for writes, or feed its raw history to a
new typed store.** A successful native open, matching DBI flags and key length,
or a successful replay does not identify a key codec. Even read-only typed
lookups can return another row. Use a copy and the original application's
schema, ABI and codec to plan an offline conversion.

For one attested `rows` map see the [offline migration example](#offline-migration-example).
The following characterization of `KeyValueTable<K, uint32_t>` is **not**
format detection. It compares release `v1.0.1` with the headers
at `b0c5aa0baab5291cef8fbe67cc7e47f93b316033`. Results below are from GCC
15.2, C++11 and C++17, x86-64 little-endian MinGW (LLP64) and Linux (LP64).
Do not generalize typedef identities or object representations to other ABIs.

## Physical layout

`I4` and `I8` mean `MDBX_INTEGERKEY` with a **native-endian unsigned**
4- or 8-byte integer used by the comparator. `B4`, `B8` and `B16` mean
bytewise order without that flag. A type's C++ width is not its key width.
The current signed rank widens to the physical width and flips its sign bit.

| Logical key | Windows: old → current | Linux: old → current | Observation |
| --- | --- | --- | --- |
| `bool` | B4 → I4 | B4 → I4 | Same 0/1 bytes; different comparator. |
| `int8_t`, `signed char`, `int16_t` | B4 → I4 | B4 → I4 | New signed rank. Old short keys were already four bytes. |
| `uint8_t`, `unsigned char` | I4 → I4 | I4 → I4 | Unchanged samples. |
| `uint16_t`, `char16_t`, `char32_t`, `wchar_t` | B4 → I4 | B4 → I4 | Comparator changed. The `wchar_t` domain is 16 vs 32 bits. |
| plain `char` | I4 → I4 | I4 → I4 | Now an unsigned code unit. Previously sign-extended for signed plain char. |
| `int32_t`, `int64_t` | I4 → I4, I8 → I8 | I4 → I4, I8 → I8 | New signed rank with unchanged flags. |
| `uint32_t`, `uint64_t` | I4 → I4, I8 → I8 | I4 → I4, I8 → I8 | Unchanged samples. |
| `long`, `unsigned long` | B4 → I8 | I8 → I8 | Physical width now 8 even on LLP64. Signed rank changed. |
| `long long`, `unsigned long long` | I8 → I8 | B8 → I8 | Old flags depended on the fixed-width aliases. Signed rank changed. |
| `float`, `double` | I4 → I4, I8 → I8 | I4 → I4, I8 → I8 | Sortable transform; now one zero, NaN keys rejected. |
| signed / unsigned `__int128` (when available) | B16 → B16 | B16 → B16 | Object bytes → big-endian, sign bias for signed. |

The old signed 32/64-bit zero is read as the new minimum, and vice versa.
For plain signed `char`, old `0x80` is missing under the new key; the
difference disappears with GCC `-funsigned-char`. Old unsigned 128-bit
one appears at 2^120. If only `-0` was stored, looking up either zero misses;
if both were stored both lookups return the old `+0` row. Stop on collisions:
do not silently choose a winner. Enumerate physical rows with the source
codec, including non-canonical keys. Known-key lookups or a legacy
`db_load()` that uses `deserialize_value` for keys are insufficient.

## Offline migration example

The [driver](../tools/migrate_v101/migrate.py) creates a **separate, private
candidate**. It does not update the source, publish a path, switch an application
or convert replication history. Run this only offline with trusted files and
directories. Stop writers, close all connections, make and retain a consistent
backup. Use a disposable single-file copy, not a live database. No native
process opens the original: the driver copies it again so the old lock file
is also isolated.

Supported input: **exactly one** v1.0.1 `KeyValueTable<K, uint32_t>` named
`rows`, built-in order, no other named or unnamed data, sequences or canary,
0 to 1,000,000 rows, same little-endian LP64 or LLP64 ABI throughout.
Use ASCII target paths on MinGW. Require **independent application evidence**
of version, comparator, schema, ABI, count, source file SHA-256 and logical
records from the same frozen point. Do not generate that evidence by decoding
the file with the migration tool. A matching file digest does not prove a schema.

| Argument | K | Python record format (key, value) |
| --- | --- | --- |
| `i16-u32` | `int16_t` | `<hI` |
| `i32-u32` | `int32_t` | `<iI` |
| `i64-u32` | `int64_t` | `<qI` |
| `f64-u32` | finite IEEE 754 `double` | `<dI` |

Build the two programs separately using the [installed-package fixture](../tests/storage_checked_open/CMakeLists.txt).
Use Python 3.8+, CMake 3.18+, C++11 or 17, the clean `v1.0.1` checkout
(`1cc8ab7d9f568e77f710404163305bfa951ad8aa`) and its own static libmdbx
0.13.7 (`566b0f93c7c9a3bdffb8fb3dc0ce8ca42641bd72`). Pin the new installed
development package and its separate 0.13.12 or 0.14.4 provider. See the
`storage-admission` job in [CI](../.github/workflows/ci.yml) for exact
source and tag checks. Replace these paths; use a fresh build directory.

```sh
cmake -S tests/storage_checked_open -B tmp/import -DCMAKE_CXX_STANDARD=11 \
  -DTAG_ROOT=/src/v1.0.1 -DTAG_NATIVE_INCLUDE=/src/libmdbx-0.13.7 \
  -DTAG_NATIVE_LIBRARY=/build/old/libmdbx.a -DCMAKE_PREFIX_PATH=/opt/new-native \
  -DMDBXC_ALLOW_PRERELEASE=ON -Dmdbx_containers_DIR=/opt/new/lib/cmake/mdbx_containers
cmake --build tmp/import --parallel 2
ctest --test-dir tmp/import -R '^migration_v101$' --output-on-failure -V
```

For the logical digest, hash the ASCII header `rows/1 <schema>\n` (one LF),
then all fixed-width records sorted **as byte strings**, preserving duplicates
and the sign of a floating zero. This uses logical keys, not storage ranks.
Example for two independently recorded pairs:

```python
from hashlib import sha256
from struct import pack
rows = [(0, 111), (-2147483648, 222)]
print(sha256(b"rows/1 i32-u32\n" + b"".join(sorted(pack("<iI", *r) for r in rows))).hexdigest())
```

Supply the two lowercase digests from the inventory. For the two pairs above
`ROWS_SHA` is `d1347486edfdb3dd076e921ad4d47d404b61894522022a10c8e87b93fe2f1217`.
Use `LE-LLP64` instead of `LE-LP64` for the corresponding Windows ABI.

```sh
python3 tools/migrate_v101/migrate.py --bin-dir tmp/import create \
  frozen.mdbx candidate i32-u32 LE-LP64 2 "$FILE_SHA" "$ROWS_SHA"
python3 tools/migrate_v101/migrate.py --bin-dir tmp/import verify \
  frozen.mdbx candidate i32-u32 LE-LP64 2 "$FILE_SHA" "$ROWS_SHA"
```

The old reader scans every physical row in one read-only transaction and
round-trips each key with the old encoder. The driver checks the logical
digest **before** starting a writer. The new process initializes a fresh
Checked environment, creates the schema, then commits the converted rows,
metadata and static audit index in **one data transaction**. After disconnect
it opens the copy read-only. Another export and independent process verify the
same copy. Verification compares counts, point values, complete ordered range,
range through zero, metadata and every index entry. Budget space for a
temporary file copy, the candidate, one write transaction and in-memory
sorting of all records.

**Cutover is manual.** Require successful `create` and `verify` and the
application's own read-only acceptance. A file, a valid MXCT catalog or
an empty schema is not success. The candidate path is `candidate/data.mdbx`.
Use `StorageMode::Checked`, `max_dbs >= 4`, `no_subdir = true`, no Sync,
exclusive access and rebuilt readers. Besides `rows` and the private catalog:

- `metadata` is a string/string map storing `schema = rows-by-value/1` and
  `source = v101-rows/1 <schema> <abi> <file-sha> <count>\n`.
- `by_value` maps `uint64_t(value) << 32 | source_cursor_ordinal` (zero-based)
  to the canonical key. This is a snapshot index, **not** maintained by
  later writes. Rebuild or maintain application indexes transactionally before
  enabling writes.

On failure or interruption do not serve the directory; retry the immutable
source into a **new path**. To roll back **before any new writes**, close the
new process, restore the former application and original path together, and
compare the frozen data again. After writes, a switch back would lose updates:
use a separately reconciled export. Do not fall back to Unchecked or use
`adopt_v101_copy` for signed keys.

One old negative zero becomes the new zero. Both zeros together, duplicate
logical keys, non-finite doubles, invalid ranks and contradictory claims are
refusals, not a last-writer policy. Resolve collisions outside this example
with an audited application decision. For `long`, `size_t` and other ABIs,
export on the original ABI to explicit widths with domain checks. For
DUPSORT preserve multiplicity and order with a dedicated converter. For
`AnyValueTable` use the application's known per-key types: v1.0.1 wrote
raw values even with its tag switch enabled. Neither tagged nor raw
`AnyValueTable` is admitted. Unknown schemas, arbitrary user indexes and
metadata require their own migration plan.

## Rebuild a signed secondary index from authoritative rows

A positive application reference is still a **signed key** if the old
index used `int64_t`. An unmarked DBI can keep the same flags and width
while a lookup by reference misses. An upsert based on that miss can
allocate a second ID. Do not repair this with a fallback lookup, in-place
re-encoding or an unverified read-only open.

The [four-table test](../tests/storage_checked_open/secondary_test.py)
is an application migration rehearsal, **not** another input format for
`migrate.py`. Use the same installed-package build as above and run:

```bash
ctest --test-dir tmp/import -R '^migration_secondary_index_v101$' --output-on-failure -V
```

1. Stop writers and retain a consistent offline backup. Use the old
   application codec on a private copy. Enumerate every primary record
   and group membership in one reader. Check each positive reference
   against its actual owner, not just the index count. Zero is unassigned
   in this schema. Stop on stale links, duplicates, unknown metadata or
   discrepancies with the independent application inventory.
2. Transfer logical rows and the stored next ID. Deleted and reserved IDs
   make `max(live ID) + 1` unreliable. Derive the new signed index from the
   rows using the **new** encoder. In this example distinct native DUPSORT
   pairs become unique `(uint64_t(group) << 32) | id` keys. This preserves
   several IDs per group, not repeated identical pairs. The application
   must explicitly support this new schema.
3. Use a fresh private Checked destination with five DBI slots, including
   its catalog. Commit all data and indexes in one writer. A failed
   import can leave an empty schema: never serve it. Reopen in a separate
   process, compare all records and index links, group multiplicity,
   deletions and sequence metadata, then test rollback with the old
   executable and backup **before** permitting any writes. Switch the
   application and store together only after these checks. With all
   processes stopped, the test atomically replaces a selector for both
   paths on the same filesystem and exercises rollback. This does not
   prove power-loss durability. Never replace a mapped MDBX file or
   silently discard writes made after cutover.

## Replication is not conversion

The release has no sync. For old raw capture we used
`a5f183dd2d9e6ba3cbc74317b868bf7a1de18d91` (before the signed change).
Its sample DBI flags, widths, marker values, key bytes and cursor order
matched the release on each host. Each capture has 23 DBIs with 128-bit
support, 21 without. The test uses one put-only batch per type.

| Sender → receiver | Pull response | Standalone ChangeBatch v1 → local push + retry |
| --- | --- | --- |
| Old → old, current → current | Same-version decode succeeds | Physical inventory preserved |
| Old → current, current → old | Transport v2 ↔ v5 rejected | Physical inventory preserved, no key translation |

The second experiment feeds individually decoded batches to a fresh receiver;
it does **not** forward a rejected message. A byte-exact replica can reproduce
the same wrong typed lookups as the old file. The ordinary
`test_sync_numeric_keys` also covers delete/reinsert and omitted flags on
**pre-created compatible DBIs**. That is not an old codec simulation.

Even `b0c5aa0b` → `b0c5aa0b` from Linux to Windows stored all batches and advanced
the cursor. On re-encoding Windows `long`, the LP64 minimum and maximum
became 0 and -1; `unsigned long` maximum became 2^32−1. Windows rejected
`wchar_t` bits `ffffffff` at key decode. In the reverse direction these
samples round-tripped.

The checked decoder now rejects all four out-of-domain ranks instead of
narrowing three. It also rejects non-0/1 booleans, NaNs and the physical
negative-zero rank. Either input zero still encodes as positive zero.
This only protects operations that **decode** stored keys, e.g. scans and
bounds. Raw apply still stores bytes and advances the cursor. Point lookups
need not decode keys, and an old signed rank may be valid with a different
meaning. A decode error aborts a table-owned transaction; roll back your own
writer on error. See `tests/numeric_decode_test.cpp`.

Require a common logical domain, key/value encoding,
byte order, comparator and schema **before** raw replication, including
snapshot replacement. Prefer explicit fixed-width schemas. The current raw
path cannot establish these guarantees from DBI flags or wire version.

## Reproduce

The normal CTest targets are `numeric_key_contract_test` and
`test_sync_numeric_keys`. The first
checks libmdbx ranks, exhaustive 8/16-bit domains, point reads, bounds and
both range directions after reopen. For historical data run the optional
isolated fixture at `tests/numeric_compat/CMakeLists.txt`. It builds three
separate programs, not a mixed-header binary. Use clean local source roots
at the revisions above (`v1.0.1` = `1cc8ab7d9f568e77f710404163305bfa951ad8aa`),
libmdbx 0.13.7 for the tag, and a 0.13.12 prefix exporting `mdbx::mdbx`
for both sync builds. Replace the sample paths and repeat for C++11 in a
separate directory.

```sh
cmake -S tests/numeric_compat -B tmp/compat17 -DCMAKE_CXX_STANDARD=17 \
  -DTAG_ROOT=/src/v1.0.1 -DOLD_SYNC_ROOT=/src/a5f183dd \
  -DTAG_NATIVE_INCLUDE=/opt/mdbx-0.13.7/include \
  -DTAG_NATIVE_LIBRARY=/opt/mdbx-0.13.7/lib/libmdbx.a \
  -DCMAKE_PREFIX_PATH=/opt/mdbx-0.13.12
cmake --build tmp/compat17
ctest --test-dir tmp/compat17 --output-on-failure -V
```

Each run keeps fresh fixtures under the build directory. Native cursor
inventories list DBI, flags, key length, row marker and hex key in cursor
order. The release file is opened read-only and its SHA-256 checked after
inspection. Use only disposable test data. For cross-host replay, set
`-DPEER_CAPTURE_DIR=<other run's printed fixture directory>` on a second
configure. Use the same type list and plain-char mode. Only the test
captures and text inventories are copied, not the database. By default any
current → current domain loss fails the test. To reproduce the **known**
Linux → Windows failures as a characterization, also supply
`-DPEER_EXPECT_ISSUES=wchar:rejected,long:rejected,long:rejected,ulong:rejected`
with the checked decoder (on the baseline, replace the last three
`rejected` entries with `changed`).
An unexpected difference, including a missing expected symptom, still fails.
This optional test describes the unchecked versions above, not a requirement
to preserve unsafe behavior after adding format checks.
