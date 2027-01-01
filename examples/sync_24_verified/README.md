# Verified Ordered replication on a trusted host

[Русский](README-RU.md) · [Experimental MXVO/1 contract](../../guides/sync-v0.1-readiness.md#mxvo)

This standalone example uses an **installed package**, the optional Simple-Web
HTTP provider and POSIX file locking. It is not a service, production witness,
leader election mechanism or an upgrade to an existing listener. Keep every
file and process on one trusted host with private local storage. Do not expose
the server or the witness to untrusted clients. A writer and its replicas must
share one **independent** witness directory for this partition and term. Never
restore or copy that directory together with a node.

## Build and test

Install libmdbx and mdbx-containers separately as in the repository's
[build guide](../../guides/build-and-test.md). Substitute absolute install paths.
Use a fresh build directory per standard, revision and dependency. Omit
`MDBXC_ALLOW_PRERELEASE` for stable packages; the shown command deliberately
selects a development package.

```sh
cmake -S examples/sync_24_verified -B tmp/mxvo -DCMAKE_CXX_STANDARD=11 \
    -DCMAKE_CXX_EXTENSIONS=OFF -DCMAKE_PREFIX_PATH=/absolute/native \
    -Dmdbx_containers_DIR=/absolute/headers/lib/cmake/mdbx_containers \
    -DMDBXC_ALLOW_PRERELEASE=ON
cmake --build tmp/mxvo --parallel 2
ctest --test-dir tmp/mxvo -V --no-tests=error
```

The optional provider uses the project's pinned Asio and Simple-Web sources.
For an offline build, pass `FETCHCONTENT_SOURCE_DIR_MDBXC_ASIO` and
`FETCHCONTENT_SOURCE_DIR_MDBXC_SIMPLE_WEB_SERVER_SOURCE` pointing to those
checkouts and `FETCHCONTENT_FULLY_DISCONNECTED=ON`. CTest requires Python 3.8+
and loopback sockets. To build just the executable use `-DBUILD_TESTING=OFF`.
[verify.py](verify.py) uses private temporary databases and force-stops only
its own child processes. It tests recovery, failure boundaries, answer loss,
normal and compact backups, 1/2/4/10 receivers with up to four concurrent
transfers, and size limits. Reported RSS is the maximum child high-water mark
so far (KiB on Linux), not the sum across hosts; site allocation is a sample
of occupied storage after first publication. Latency includes receiver startup,
transfer, reopen and readback. The normal five-minute attempt TTL is not used
as a sleep or substituted with a short benchmark TTL.

## Two processes

Use the same new working directory and absolute path to the executable
(`mxvo` below) in both terminals. Write two configuration files there. IDs
1..255 expand to 16 repeated bytes **only in this example**. Do not generate
production identities this way.

```ini
# One file per node (writer.cfg)
path=writer.mdbx
witness=proof
db=7
partition=3
incarnation=4
epoch=1
writer=1
node=1
receiver=2
```

```ini
# receiver.cfg
path=copy.mdbx
witness=proof
db=7
partition=3
incarnation=4
epoch=1
writer=1
node=2
port=0
```

In the first terminal, provision a new witness once. The sample fixture
represents an **independent, quiescent** application before capture. The
import opens it read-only, verifies its explicit schema/scope declaration,
fixed inventory and append ordinals and commits one bounded genesis frame.
Use `create` instead of `fixture` and `import` for an empty writer.

```sh
mxvo writer.cfg provision
mxvo writer.cfg fixture before.mdbx
mxvo writer.cfg import before.mdbx
mxvo writer.cfg put EURUSD 1.05
mxvo receiver.cfg new-server
```

In the second terminal replace `PORT` with the printed number. The first
command sends one frame; exit 3 reports incomplete transfer. The second catches
up, reopens the initial staging file automatically and proves its prefix.

```sh
mxvo writer.cfg dispatch PORT 1
mxvo writer.cfg dispatch PORT
```

Enter `read 2` at the receiver. Expect one quote (hex key/value), one binary
row and three ordered events, including a duplicate. Then enter `stop`.
Restart with `mxvo receiver.cfg serve`, dispatch again to the newly printed
port and check `read 2` even if the outbox is empty. A new process opening a
node invalidates its old session. In particular, a separate writer invocation
can invalidate a previously verified read. Use `fanout 2:PORT 3:PORT ...`
from a single writer invocation for simultaneous readers with distinct
configuration files, paths and IDs. Up to 16 routes are supported by default.

## Operator boundary

- `create` and `new-server` require unused paths and IDs. `inspect` reports
  durable local state. `read [H]` refuses an unverified, old or lagging view.
  `put K V`, `append K V`, `remove K`, `clear` (rows only) and `fill K N`
  are local commits. `fixture PATH empty-events` also tests an empty map.
  Use a new path on a local filesystem supporting hard links. The fixture
  is built in a private `PATH.mxvo-fixture` directory and linked into place
  after close. Neither an existing target nor a leftover staging directory
  is reused. After interruption keep both for inspection and use a new path.
- `backup PATH [compact]` creates a candidate, not a new identity. Keep the
  previous files. Rebuild a rejected recipient with a new path and ID. Never
  edit its cursor or copy service DBIs. Switch readers only after readback.
- `revoke` irreversibly closes this demonstration term. Stop all participants
  first, preserve the witness, reconcile the data and provision a different
  term, files and directory under external supervision. A copied witness or
  competing supervisor is outside the model; the library cannot detect an
  indistinguishable joint rollback. A local success is not a remote receipt.
- `message_bytes`, `ttl_ms` and `fresh_ms` control compatible limits. Fault
  testing only: `lose=N` drops one data reply at N; `barrier=before-local`,
  `local`, `before-apply`, `applied`, `ack`, `cleaned` or `published` (after
  successful `dispatch`) prints a barrier and suspends the process.
  Do not use these controls in live configurations.
- The example explicitly registers **only** POST
  `/mdbxc/experimental/mxvo/1` on 127.0.0.1. Default Simple-Web listeners
  still expose pull/push only (logical and MXVO requests receive 404).
  HTTP 200 alone does not mean verified success. Exit 2 stops the command;
  inspect both durable sides before deciding how to recover.

### What a controlled handover proves

The test kills the sender after publication. The receiver can still serve
the confirmed cut while its session, witness, freshness and lag checks hold.
A later local commit without a receipt leaves **one commit at risk** in this
fixture, not a general RPO bound. The stale read is refused. The supervisor
recovers the original writer, catches up and verifies the application view.
If it cannot reconcile the suffix, it must stop.

Only after stopping both endpoints and revoking the old term does the test
appoint a new writer. It rebuilds this small ASCII data set on a private path,
checks rows and duplicate order before routing and starts a fresh follower on
the former writer's host. Positions restart in the new term. This is a
supervised application export, not promotion of a copied MDBX file, automatic
failover, or a generic binary migration procedure.
