# Release readiness

**Development only. Do not tag 2.0.0-rc.1 or upgrade existing stores in place.**
The earlier corrective-branch checklist (including #334) was not evidence
of compatibility with v1.0.1. Historical milestone 1.0.2 is not a release.

## Channels

- `stable` carries releases. Pin the exact release tag, currently `v1.0.1`.
  Preserve the 1.x line while qualifying 2.0. Do not infer the current
  release from the nearest reachable tag on `main`.
- `main` carries development builds. A numeric CMake version and a source
  suffix identify `2.0.0-dev`. Pin an exact reviewed commit and follow
  [package selection](guides/build-and-test.md#release-channels).
- Clear the suffix only as part of a reviewed stable release. Match the
  project version, changelog, package checks and exact stable tag. Stable
  version files use SameMajorVersion; prereleases must not satisfy a
  stable version request. Require both `MDBXC_ALLOW_PRERELEASE=ON` and
  the package directory for an unversioned development lookup. Test
  competing prefixes and a cached release path replaced by development.

## Before any 2.0 release candidate

1. Freeze the supported checked access paths, including ordinary opens,
   read-only access and writes. Verify rejection of unknown, unmarked,
   corrupt and incompatible data **before** typed access. Flag equality,
   matching physical width and a valid descriptor for a C++ type alone
   cannot establish a table's origin. See [storage proposal #369](https://github.com/LimiNode/mdbx-containers/pull/369).
2. Repeat [numeric upgrade fixtures](guides/numeric-key-compatibility.md)
   against the actual candidate, including LP64, LLP64 and both C++ modes.
   For legacy signed 32-bit keys check that zero and the minimum do not
   silently exchange meanings. Include signed zero, out-of-domain ranks,
   duplicate layouts and tagged versus raw heterogeneous values.
3. Document backed-up, offline conversion with the original key codec
   and ABI. Reconcile collisions explicitly; verify identities, indexes,
   metadata and queries after reopen. Keep the original for rollback.
   Require a full consumer rebuild; this is not a data conversion.
4. Qualify or explicitly exclude every unsupported replication path.
   Sync is experimental. Wire compatibility is not storage compatibility.
   Require proof of the source history before incremental handover after
   a restore or clone. Without proof, rebootstrap; do not reuse a cursor.
   Cover raw apply and snapshots independently before promising either.
5. On the exact candidate run CI, native checked reads, sanitizer suites,
   installed consumers and supported libmdbx versions on the documented
   platforms. Record versions, commands, logs and failures, not just
   workflow colors. Run post-merge CI on the integrated revision too.

### Open qualification finding: custom key equality

On Linux x86-64, the existing [composite key test](tests/composite_key_test.cpp)
aborts in native `cursor_put` with assertions enabled in libmdbx 0.13.12
and 0.14.4. The custom comparator equates `long-key` and `l`; replacing
`old` with `new` via the shorter key also reproduces with plain
`mdbx_put`. This is not a failure of the built-in numeric ordering or
the bounded read APIs. Qualify how equivalent keys of different lengths
are written, including the bytes used for capture, or explicitly exclude
this case. A passing build with native assertions disabled is not proof.

## Documentation publication

The publish workflow builds one site: the exact tagged `stable` tree at
the root, the development revision at `/dev/`. A PR only builds an
artifact. A push to a branch runs the workflow stored on that branch:
until the stable branch has the new workflow, dispatch **from main** after
tagging stable. An untagged stable tip stops publication. The hosting
source is the root of `gh-pages`, a generated branch (retain any CNAME).
The deploy job requires branch write and Pages build permissions.

The Linux build checks the downloaded artifact against the staged output
and the published stable HTML paths before deploy. Inspect a preview
without extracting case-only pairs such as `Config` and `config`
on Windows: `python3 .github/scripts/check-documentation.py documentation.zip`.
This checks static links and anchors, not external URLs or JavaScript execution.
Use a case-sensitive filesystem to extract the site.

Verify the published tree SHA against the Pages build and check both
live version labels. A successful Doxygen invocation is not a deployment.
Inspect owned-header warnings separately. No release, tag or branch
promotion is performed by the documentation workflow.
