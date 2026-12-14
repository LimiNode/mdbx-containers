# Physical read comparison

Build `bounded_read_benchmark` and `bounded_read_no_sync_benchmark` with
`MDBXC_BUILD_BENCHMARKS=ON`. Run each executable once in a **fresh separate
directory**. It creates two local MDBX files and emits CSV to stdout.
The sync-enabled build attaches a rejecting capture sink after seeding:
reads must not publish changes. This is not a replication throughput test.

[Local sample](bounded-read-mingw-2026-12-14.csv): Windows x64, Xeon E5-2696
v3, MinGW GCC 15.2, Release `-O3 -DNDEBUG`, libmdbx 0.13.12, C++11/17,
sync OFF/ON. Single process at a time; ordinary shared host, no CPU isolation.
One warm read-only snapshot per payload size, 1,024 uint32 keys, binary
values. First 128 or all 1,024 shuffled keys (seed 338) for point reads,
all rows in key order for scans. A checksum samples two bytes per value;
all paths must match. This models selective inspection, **not** hashing
whole values, cold storage latency or decoding nested structures.

After warmup, p50/p95 are order statistics 16 and 30 of 31 **batch times
divided by row count**, not independent operation percentiles. Throughput
is derived from p50. Raw controls omit wrapper validation. The view-vs-native
delta includes admission, lookup and bounds checks as well as dispatch.
No inference of zero-cost callbacks. One additional batch counts ordinary
C++ new/new[] calls and requested bytes; not C allocations or mapped pages.
Owned/decoded payload bytes are logical counts for byte-vector copies,
not total memory traffic. The positive control requires at least one
payload allocation per owning read; a one-byte-short lookup must not
decode or allocate a payload. An earlier string-based probe failed to
observe owning allocations and was discarded, not reported as zero.

For example, C++17 sync OFF, 1,024 shuffled 32-byte values: median ns/row
173 native, 255 find, 329 bounded owning, 238 bounded view. For 32 KiB:
206, 4,187, 4,351, 265 respectively; 32 MiB of owning value copies per
batch versus none for views. At 32 KiB, sequential ns/row were 55 native,
3,970 typed, 64 bounded view. With sync ON the corresponding scan numbers
were 54, 3,653, 65. Small owning reads pay measurable overhead. Keep the
original default; these numbers are evidence for explicit bounded reads.
