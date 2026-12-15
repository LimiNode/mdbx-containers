# Release readiness

## Infrastructure beta candidate — 2026-12-15

**HOLD for owner review.** This is a prospective composition, not a released
library, a merge request for the entire stack, or a request to change a pin.
CMake still reports `1.0.2`. Observed tags: `v1.0.0`, `v1.0.1`; the GitHub
Releases API returned no releases. The exact-name vcpkg port and Conan Center
recipe paths were absent; private or differently named packages were not
inventoried. **Propose 2.0.0-beta.1**, not activated, if public tag
compatibility determines SemVer. The earlier 1.1.0-beta.1 suggestion compared
only against `10597271`. It is not justified for the last public tag without
a separate compatibility decision. Earlier unreleased sync changes in the
[changelog](CHANGELOG.md) also include protocol changes. Do not mix wire versions.

### Historical tag gate — HOLD

The [standalone probe](tests/cmake/tag_compatibility/CMakeLists.txt) compares
three separate processes, without changing any library code or configuration:

- Annotated `v1.0.1` peels to `1cc8ab7d9f568e77f710404163305bfa951ad8aa`.
  It is not an ancestor of the current main. Its public include tree
  `04a386bc2e164e31cd3ea469dbcd8a18e8fa89c8` matches the merge base.
- Baseline is exact main `1059727170e586a7c6bbf8d40368632302024613`.
- Candidate is the relocated #345 package (qualification head
  `18b4dd0d3530ffd9d4938d0ee98734bcb161f6c6`, same public headers as the
  runtime candidate below). All use the same real SYSTEM provider, MinGW
  GCC 15.2 Release, sync off. The tag and baseline use public headers only.

| Check | Tag vs either modern build | Main vs candidate |
| --- | --- | --- |
| String key/value and untagged `AnyValueTable` | Exact in both directions, embedded NULs and non-ASCII bytes | Exact |
| Tagged `AnyValueTable`, tag writer | Modern reader throws `std::bad_cast`; original seven bytes still present | Exact |
| Tagged `AnyValueTable`, modern writer | Tag reader returns the entire frame (71 bytes here), not the seven-byte value | Exact |
| C++17 positional `Config`, final `true` at field ten | Tag sets `read_only=true`; both modern builds set `max_dupsort_value_size=1` and leave `read_only=false` | Same behavior, **not** legacy parity |

At the tag, `set_type_tag_check(true)` set a flag but both prefix helpers
returned the raw value. Since `8c898a83c`, enabled writes use `MDBXCAV1`,
a four-byte little-endian tag length, tag and payload. The default tag is
compiler-dependent. The probe checks the whole frame, not just its size.
Never infer how to read a mixed population from a matching byte prefix.
The configuration field was inserted in `b7d5bfb4e`; use named member
assignment and audit positional initializers. The diagnostic **never opens**
the positional configuration. Both changes predate this candidate.

Other source-level differences, not storage migration claims: the old empty
`KeyTable<K,V>` placeholder is now a real `KeyTable<K,Options>` key set
(with default options); the `KeyMultiValueTable<K,V>` placeholder is now a
duplicate-aware table with an optional third policy. The tag's optional
`MDBXC_BUILD_STATIC_LIB` was removed in `6dc7fe5ce`. Rebuild all translation
units together; no old binary or static target compatibility was tested.

**Strict legacy parity is RED**: 14/18 C++11 and 15/21 C++17. Four directed
tagged cases fail in each standard, plus two positional examples in C++17.
The diagnostic mode requires the exact observed differences (18/18, 21/21);
it is not a pass on the legacy contract. Both modes use fresh scratch data
per directed case. Readers use existing tables on writable connections
because the old wrapper begins a writer on open. The writer also re-reads
after a successful diagnostic. Never use live data.

After preparing the relocated package as below, set `tag_include` and
`old_include` to the tag and main public include directories respectively.
Run once per standard in fresh directories (`std=11`, then `std=17`):

```sh
cmake -S tests/cmake/tag_compatibility -B "tmp/tag-$std" -G Ninja \
  -DCMAKE_PREFIX_PATH="$PWD/tmp/relocated;$provider" \
  -DMDBXC_TAG_INCLUDE="$tag_include" -DMDBXC_BASELINE_INCLUDE="$old_include" \
  -DCMAKE_CXX_STANDARD="$std" -DCMAKE_BUILD_TYPE=Release
cmake --build "tmp/tag-$std"
ctest --test-dir "tmp/tag-$std" --output-on-failure -V
cmake -S tests/cmake/tag_compatibility -B "tmp/tag-$std" -DMDBXC_REQUIRE_TAG_PARITY=ON
ctest --test-dir "tmp/tag-$std" --output-on-failure  # expected RED
```

This does not qualify every historical type or compiler. No migration, legacy
reader, default, pin or version change is included. Decide the supported
upgrade path and release number explicitly before publishing.

### Exact inputs and disposition

Main `1059727170e586a7c6bbf8d40368632302024613`. Review the narrow deltas
in this order. Each integration needs owner approval, normal branch protection,
actual main/tree verification, and requalification of changed successors.

| PR | Reviewed head | Disposition |
| --- | --- | --- |
| #334 | `2c066f88baaf172fbb0a35366958454909ed75ae` | First corrective candidate; preserve #335/#336. Comparator-aware reconciliation, mixed catalog, preflight, lifetime and transaction fixes. |
| #341 | `244e93b469bef74498629d005bbbec1fd5ccd1fc` | Capture, terminal writer handoff and suppression retirement. Preserve these hooks when layering activation. |
| #338 | `ea838ee0d8ad7d66e8d9db9ee83ff0e7477bf196` | Activation identity. Resolve transaction lifecycle against the previous two. |
| #339 | `a8f9c555e2b3a78606b9c5dd697d63ccd244723c` | Stacked on #338; shares named lookup with #334. |
| #340 | `3747e9b25aab7d160ce82da4d74602506b0a5787` | Sibling on #338. Bounded owning and borrowed raw reads. |
| #342 | `19050b973ad40ae48a9e0248d1c199ff7d41ff81` | **Evidence only**, not a merge unit. Combines the first five; tree `bd0e9a4386dbf7f9a42c59344528cf708c7b8a33`. |
| #343 | `c8efe9100d38be9711312f6a3b4b761de9829a8d` | Strict transaction tables and typed inspection. Restack just the delta over #342 after the underlying queue. |
| #344 | `2b02e9075d4a62390a8d30768be506e9698cac27` | Independent read-only vector fix; can proceed separately. |
| #332 | `dd19f36c1ed4735cf5add795b6bb44a5bdf9991d` | Separate design, not implementation or a dependency. |

Runtime candidate `39658ac039087fc81d1fea78658cf7bd9da61d04`,
tree `cea7cb615baab5ebf7ac8cbc69d27835aa6678d7`, combines #343 and #344.
The standalone test commit `77ac55f1be91b9592acc549eebe4e10f09d04019`
adds no library source. Its tree is `f8364cd7021aab93c2c2a12d18df24ed2fa8e168`.
The final qualification commit adds documentation only. Keep its exact
hosted check URLs, head and tree in the Draft receipt, not a self-referencing
commit. Its consumer tests and documentation are separately reviewable;
do not merge the qualification branch as a substitute for the narrow queue.

### Capability and compatibility boundaries

| Area | Candidate | Limits |
| --- | --- | --- |
| Header-only C++11/17 | Existing owning APIs, generic keys, strict byte operations and mapped views. | Recompile every translation unit together with one macro/profile selection. No binary ABI or cross-module activation guarantee. |
| Transaction identity | Local activation, native snapshot and owning connection are distinct. | No persisted token, replication identity, lease or distributed fencing. |
| Inspection | Effective limits, actual catalog entries, named table count and exact flags. | Not handle occupancy. Flags do not identify comparator or integer width. Inspection is not a point lookup. |
| Transaction-bound access | Caller writer or reader; existing/create-only; bytewise prefix and bidirectional seek, native uint64 keys. | Known data order required. Do not externally close, rebind or change comparators. Tracking ordinary wrappers is opt-in. The general comparator-neutral prefix traversal is a scan. |
| Mapped reads | Shared cumulative budgets before delivery. | Views expire on return. No retention, reentry, invalidating mutations or ending/moving the transaction while borrowed. |
| Sync | Optional. Managed capture or flush failure after mutation prevents commit. | No automatic schema replication on empty create. Raw support is per family; automatic logical adapters have separate journals and constraints. Use one authoritative or externally serialized writer. |
| Persistence | No new storage or wire versions versus `10597271`. | Native integer order, compiler-dependent type tags and host ABI remain constraints. Not proof against arbitrary corruption or across all historical/library versions. |

See the [table API](guides/table-api-guide.md) and
[sync coverage matrix](guides/sync-table-coverage.md). No claim of
multi-writer convergence, distributed leases, logical persisted resume,
or general selective transport recovery. The existing HTTP master/replica
and mesh checks are specific process scenarios, not a conflict protocol.
Downstream sync opt-in remains a separate decision.

### Local checks on the combined candidate

Counts include CTest setup and cleanup fixtures where present, not that
many independent scenarios. The real SYSTEM provider was built from
`fc8b8e4697e0ef8b2cd5aee1f2d9fb0974fc665f` (amalgamation header
`v0.14.2-239-gf02137ac`, **not** the unmodified 0.14.2 tag). BUNDLED
is the unchanged `v0.13.12` submodule `5315e9905b525a0a183b76fc787317c51076f944`.
Documentation CSS is pinned to `568f56cde6ac78b6dfcc14acd380b2e745c301ea`.

| Lane | Result | Scope |
| --- | --- | --- |
| Windows MinGW-w64 GCC 15.2 C++17 Release SYSTEM | 34/34 plus stress 3/3 | Transaction ON/OFF, strict tables ON/OFF, inspection, bounded access, capture preparation, family faults, writer handoff, vectors and policy. Stress: three seeds, 20,000 operations each, restart and paginated multi-origin replay; 64.46 s for the body, standard timeout. |
| Linux GCC 15.2 C++20 Debug SYSTEM | 24/24 | ASan+UBSan, no sanitizer recovery. Strict ON/OFF and capture, writer handoff, vector collection, inspection, bounded access and transactions. |
| Linux Clang 21 C++17 Release SYSTEM | 24/24 | Same focused set. An earlier separate stress run on #343 at `ce777c42` timed out at 300 s on a Windows-mounted WSL volume. No timeout change. This lane does not prove a Clang stress pass. |
| Windows MSVC 19.44 C++17 Release SYSTEM | 21/21 | Same focused set except the generic transaction suite; `/Zc:__cplusplus /EHsc /utf-8 /DNOMINMAX`. Exploratory only. Bundled provider compilation failed at `mdbx.c:31103`; MSVC is **not** promoted to supported. |
| Relocated MinGW SYSTEM install | 4/4 plus optional cost check for each candidate standard | C++11 previous vs C++17 candidate, then vice versa, both writer directions. Separate executables; package found via imported target, not a mock. |
| Local Doxygen 1.11 | Generated, not warning-free | 88 warnings on both base and candidate; normalized messages matched after the candidate coverage reference was rendered as a path. Existing unresolved references and vendored xxHash duplicate main page remain. No site publish. |

Earlier independent MinGW C++11 BUNDLED / C++17 SYSTEM runs: #334 49/49,
#338 16/16, #339 and #340 13/13 each, #343 22/22 per profile. #344 also
passed 10/10 per standard using SYSTEM. These focused results are not
substitutes for the combined branch's hosted Linux, MinGW and macOS matrix.
Stacked PRs can run only advisory Archcheck due to workflow base filters.

**External consumers.** Isolated MinGW C++17 adapter probes against the
relocated install passed for a processed-key store, a CLI-provided storage
path (the consumer itself only links the target), a synthetic key-ring
smoke, a service-session suite (3 GoogleTests) and a logger clear and subsequent
payload control. These are not whole application builds. The original
logger assertion expecting the full text in a three-character preview after
clear also failed on its own dependency pin and on upstream main. The probe
saw the correct preview and full payload separately. Keep the original suite
red pending a consumer-side disposition. The main storage consumer requires
its own exact-pin, migration and performance receipt before promotion.

### Reproduce the external checks

Use a real installed `MDBX` package and an independent checkout of the
baseline public headers. Use new scratch names. Run from this candidate in
a POSIX-style shell; supply absolute paths for `provider` and `old_include`.

```sh
cmake -S . -B tmp/provider-client -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_STANDARD=17 -DMDBXC_DEPS_MODE=SYSTEM \
  -DCMAKE_PREFIX_PATH="$provider" -DMDBXC_BUILD_TESTS=ON \
  -DMDBXC_BUILD_EXAMPLES=OFF -DMDBXC_USE_ASAN=OFF -DMDBXC_ENABLE_STRESS_TESTS=ON
cmake --install tmp/provider-client --prefix "$PWD/tmp/stage"
mv tmp/stage tmp/relocated
cmake -S tests/cmake/installed_compatibility -B tmp/consumer-17 -G Ninja \
  -DCMAKE_PREFIX_PATH="$PWD/tmp/relocated;$provider" \
  -DMDBXC_PREVIOUS_INCLUDE="$old_include" -DMDBXC_PREVIOUS_STANDARD=11 \
  -DCMAKE_CXX_STANDARD=17 -DCMAKE_BUILD_TYPE=Release -DMDBXC_MEASURE_INSPECTION=ON
cmake --build tmp/consumer-17
ctest --test-dir tmp/consumer-17 --output-on-failure -V
```

Repeat in a new build with the standards swapped. For normal use, call
`find_package(mdbx_containers CONFIG REQUIRED)` and link
`mdbx_containers::mdbx_containers`. Do not put either source checkout on the
candidate include path. Each test uses fresh directories under the consumer
build. The scripts intentionally use abrupt process exits for the sync
fixtures; never point them at production data.

Cross-open cases cover byte, integer and composite keys, key sets, singleton,
sequence rows and allocator, tagged metadata, duplicate multiplicity, ordered
appends, type-tagged heterogeneous values, both hashed layouts, vectors and
their descriptors. Ordinary read-only frontiers stay unchanged. On the old
side `VectorCollection` attempts a writer even for an existing collection:
verify physical tables read-only, then separately use its original read/write
constructor. The new side opens the wrapper read-only. This exposed #344.

The sync process pair checks two user DBIs, local sequence, changelog bytes,
origin index and replica cursor with `std::_Exit` immediately before/after
source commit and replica apply commit. Replay after restart must be skipped.
Additional cross-reads cover versioned put/delete revision bytes and automatic
duplicate-journal progress. These tests are neither a power-cut simulation
nor general wire interoperability or logical recovery certification.

### Warm inspection diagnostic

MinGW C++17 Release, SYSTEM, sync off, one read transaction, one-byte key
and value. Median ns/op from nine batches after warm-up (32 inspections,
2,048 absent checks or tracked opens, 8,192 bound lookups per batch).
The hit is last in byte order. Diagnostics only; not a latency threshold.

| Named DBIs | Ordinary MainDB rows | Inspect hit | Missing | Tracked open | Bound point |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 1 | 0 | 446 | 148 | 265 | 96 |
| 1 | 1,024 | 13,018 | 282 | 406 | 94 |
| 1 | 8,192 | 110,271 | 343 | 478 | 87 |
| 128 | 0 | 15,918 | 246 | 1,901 | 95 |
| 128 | 1,024 | 31,234 | 293 | 1,877 | 95 |
| 128 | 8,192 | 128,743 | 350 | 1,958 | 98 |

Keep enumeration in diagnosis/setup. Use the same verified binding for
repeated point reads within its activation. This measures neither cold I/O
nor end-to-end application performance.

### Remaining gates

1. Confirm the full hosted matrix, installed providers, HTTP master/replica
   and mesh, and stress on the exact final qualification head. Report missing
   runner work as unexecuted, not a local pass.
2. Review the consumer test discrepancy, dependent application receipts,
   output from the actual integration tree, and version scope since the last
   tag. Do not silently extend the supported compiler or sync matrix.
3. Secure owner approval for each pending integration, then separately for
   version activation, tagging and release. No changes to branch protection.

---

<details>
<summary>Historical independent audit receipt (not the current decision)</summary>

The sections below describe the earlier audit branch and its own historical
gates. Its mock-package test and older hosted runs do not qualify this cut.

## Decision

`BLOCKED_PENDING_CORRECTIVE_MERGE`

The baseline should not be released as an infrastructure dependency until the P1 corrective changes are reviewed and merged. The corrective branch itself passes the local supported Linux matrix described below, but it is not a release because no merge, tag, or release action was performed.

## Supported local contract

| Dimension | Verified locally | Status |
| --- | --- | --- |
| Linux GCC 14.2, C++11 Debug | 233/233 CTest | Ready locally |
| Linux GCC 14.2, C++17 Debug | 234/234 CTest | Ready locally |
| Linux GCC 14.2, C++17 Release benchmarks | All four benchmark targets built and run | Ready locally |
| Installed CMake package | Consumer built and ran with fake external MDBX config | Ready locally |
| AddressSanitizer | Manual scalar and absent-DBI probe passed | Partial, full CMake sanitizer option unavailable |
| UBSan | Not run in this restored worktree | Pending |
| Clang | Toolchain unavailable | Pending CI |
| MinGW | Toolchain unavailable | Pending CI |
| MSVC | Toolchain and external MDBX combination not available | Classify in CI before support claim |
| macOS | Runner unavailable locally | Pending CI |
| Doxygen | Binary unavailable locally | Pending CI |
| GitHub exact-head Archcheck | Run 372 for verification head `15536de` | Passed |
| GitHub exact-head CI | Run 804 for verification head `15536de` | Passed |
| Real process raw HTTP smoke | `sync_18_http_node_fleet` master-replica and mesh | Passed |

## Blockers

1. Review and merge F-001, F-002, and F-003 corrective code with their regression tests.
2. Merge PR #334 after review. Its exact-head CI and Archcheck are green.
3. Run the repository Doxygen job and inspect owned-header warnings.
4. Verify the external MDBX package mode used by the release consumer. The local consumer used a fake config because the bundled build does not install an external MDBX package config.

## Non-blocking follow-ups

- Selective replication HTTP/WebSocket routing, scoped snapshot/resume, and retention
- Persisted logical recovery resume from PR #332
- Stale repository links in README and Doxygen, addressed by the follow-up documentation batch
- Sync engine header decomposition
- Reconciliation allocation profiling
- Exact-vector search strategy for large collections
- Additional allocation-failure and process-crash fault injection

## Compatibility and migration

The corrective branch does not alter persisted records, key encoding, DBI names, codec versions, or transport frames. No migration or compatibility fixture update is required.

## Release acceptance criteria

A release can proceed after the P1 branch is merged, exact-head CI is green on the supported platform matrix, and the documentation-only stale-link PR is either merged or explicitly tracked. The branch must remain free of unreviewed wire-format changes and release metadata changes.

</details>
