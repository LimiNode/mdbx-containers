# Corrective PR manifest

## 2026-12-15 integration refresh

The original records below describe earlier commits only. The refreshed branch
includes `main@1059727170e586a7c6bbf8d40368632302024613` through a normal
merge. #335 changed bulk output dispatch, #336 fixed success-path diagnostics
and ownership of a manual-begin reservation, and #337 changed the logo. None
replaces F-001–008. Reuse those changes and their tests; do not cherry-pick
them again. #338–341 remain separate reviews.

The mixed-MainDB and comparator-equivalent-key controls both failed before
the corrections on the refreshed tree in MinGW C++11/bundled 0.13.12 and
C++17/SYSTEM 0.14. A read reset is not a null handle: ending a manual reader
directly now releases the connection's reference, while a caller retaining a
reset guard still blocks disconnect and can renew. Rebuild consumers together:
the tracker gains a read-reset hook. DBI flags, disk and wire bytes are unchanged.

## Original PR

- Repository `LimiNode/mdbx-containers`
- Base `main@4ab32b5eab3cdfce95d1a6c0f05f566019793ec4`
- Branch `audit/independent-20261118`
- State `Draft`
- Merge, tag, and release actions were not performed
- Draft PR published as #334: https://github.com/LimiNode/mdbx-containers/pull/334

## Corrective scope

### P1 persistence and sync fixes

- Add MainDB catalog lookup for optional or expected-existing named DBIs
- Replace negative named-DBI probes in raw sync, snapshot, selective, logical, and adapter paths
- Copy trivially-copyable value bytes into serializer scratch storage
- Validate selective descriptors before transaction and DBI work begins

### P2 correctness and API fixes

- Remove the hidden `std::hash<KeyT>` requirement from `KeyValueTable::reconcile`
- Add explicit C++17 `std::byte` vector, deque, and list decoders
- Reject null table connections
- Reap stale manual transaction map entries after direct transaction completion
- Reject `Connection::configure` after connect

### Packaging and regression tests

- Exclude repository `AGENTS.md` files from installed headers
- Add regressions for absent optional stores, scalar serializer lifetime, composite-key reconciliation, byte decoding, null connections, and stale manual transactions

## Verification recorded before publication

- GCC 14.2 Linux C++17 Debug CTest 234/234
- GCC 14.2 Linux C++11 Debug CTest 233/233
- Release benchmarks built and executed at quick and realistic presets
- Manual AddressSanitizer probe passed for scalar lifetime and missing DBI paths
- Installed package consumer built and ran with a fake external MDBX package config
- `git diff --check` passed

## Remote publication record

- Remote corrective code commit SHA: `ec5011090259c3a67db3c10a6fa7a76c3bb8ea27`
- Draft PR number: `334`
- Draft PR URL: https://github.com/LimiNode/mdbx-containers/pull/334
- Documentation follow-up commits: `1a3f2e498604fed971e6e25faa1b88fafec0b42e`, `bd9df13de665da60006ff18d9394cb0bd8fc7975`, and `15536de40dd6f09c037d2b7c01f99dd7f3119210`
- Last full verification head: `15536de40dd6f09c037d2b7c01f99dd7f3119210`
- CI status: successful. Archcheck run `44568022084` and CI run `44568022008` completed with all jobs green, including macOS C++17 after the earlier runner cancellation was retried.

## Migration

None. Persisted and wire formats are unchanged.

## Publication record

The branch and Draft PR were published through the authenticated GitHub connector. Merge, tag, and release actions remain unperformed.
