# Numeric keys across the v1.0.1 boundary

**Do not open an unverified old DB for writes, or feed its raw history to a
new typed store.** A successful native open, matching DBI flags and key length,
or a successful replay does not identify a key codec. Even read-only typed
lookups can return another row. Use a copy and the original application's
schema, ABI and codec to plan an offline conversion.

This is a characterization of `KeyValueTable<K, uint32_t>`, not format
detection or a migration tool. It compares release `v1.0.1` with the headers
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
writer on error. See [numeric_decode_test](../tests/numeric_decode_test.cpp).

Require a common logical domain, key/value encoding,
byte order, comparator and schema **before** raw replication, including
snapshot replacement. Prefer explicit fixed-width schemas. The current raw
path cannot establish these guarantees from DBI flags or wire version.

## Reproduce

The normal CTest targets are [numeric_key_contract_test](../tests/numeric_key_contract_test.cpp)
and [test_sync_numeric_keys](../tests/test_sync_numeric_keys.cpp). The first
checks libmdbx ranks, exhaustive 8/16-bit domains, point reads, bounds and
both range directions after reopen. For historical data run the optional
[isolated fixture](../tests/numeric_compat/CMakeLists.txt). It builds three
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
