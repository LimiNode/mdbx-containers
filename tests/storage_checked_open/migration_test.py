"""Black-box v1.0.1 -> installed package migration. Only private fixtures."""

from hashlib import sha256
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


driver, writer, probe, exporter, importer = map(Path, sys.argv[1:])


def run(*cmd, data=None, refused=None):
    task = subprocess.run(cmd, input=data, capture_output=True, timeout=30)
    log = task.stderr.decode(errors="replace")
    if refused is None:
        if task.returncode:
            raise RuntimeError(f"{cmd}: {log}")
    elif task.returncode != 1 or refused not in log:
        raise RuntimeError(f"{cmd}: expected refusal {refused!r}, got {task.returncode}: {log}")
    else:
        print(f"Expected refusal: {refused}")
    return task.stdout


def digest(path):
    return sha256(path.read_bytes()).hexdigest()


def inventory(schema, fmt, rows):
    header = f"rows/1 {schema}\n".encode("ascii")
    return sha256(header + b"".join(sorted(struct.pack(fmt, key, value) for key, value in rows))).hexdigest()


def signed(bits):
    minimum = -(2 ** (bits - 1))
    return [(minimum, 222), (-1, 111), (0, 111), (1, 2**32 - 1), (-minimum - 1, 333)]


def test(directory):
    # Materialize the independently specified logical records, not an
    # inventory computed from this exporter or from physical MDBX keys.
    application = {
        "i16": inventory("i16-u32", "<hI", signed(16)),
        "i32": inventory("i32-u32", "<iI", signed(32)),
        "i64": inventory("i64-u32", "<qI", signed(64)),
        "f64": inventory("f64-u32", "<dI", [(-123.25, 99), (-0.0, 7), (0.125, 23)]),
        "empty": inventory("i32-u32", "<iI", []),
        "zeros": inventory("f64-u32", "<dI", [(-0.0, 7), (+0.0, 8)]),
    }

    def source(kind):
        path = directory / (kind + ".mdbx")
        abi = run(writer, kind, path).decode().strip()
        return path, abi

    def migrate(action, src, dest, schema, abi, count, reason=None, checksum=None):
        before = digest(src)
        cmd = [sys.executable, driver, "--bin-dir", exporter.parent, action,
               src, dest, schema, abi, str(count), checksum or before, application.get(src.stem, "0" * 64)]
        run(*cmd, refused=reason)
        if digest(src) != before:
            raise RuntimeError("original modified")
        print(action, src.name, abi, count, before, "unchanged")

    original, abi = source("i32")
    current = directory / "new store"
    migrate("create", original, current, "i32-u32", abi, 5)
    print(run(probe, "i32", current / "data.mdbx").decode().strip())
    migrate("verify", original, current, "i32-u32", abi, 5)
    migrate("create", original, current, "i32-u32", abi, 5, "target exists")
    migrate("create", original, original, "i32-u32", abi, 5, "separate target")
    migrate("verify", original, current, "i32-u32", abi, 4, "row count")
    for kind, schema, count in (("i16", "i16-u32", 5), ("i64", "i64-u32", 5),
                                ("f64", "f64-u32", 3), ("empty", "i32-u32", 0)):
        src, _ = source(kind)
        migrate("create", src, directory / kind, schema, abi, count)
    run(probe, "zero", directory / "f64/data.mdbx")
    run(probe, "negative-index-zero", directory / "f64/data.mdbx")
    migrate("verify", directory / "f64.mdbx", directory / "f64", "f64-u32", abi, 3, "secondary index")

    # Wrong ABI and unknown schema fail before creating an environment.
    rejected = directory / "not-created"
    other = "LE-LLP64" if abi == "LE-LP64" else "LE-LP64"
    migrate("create", original, rejected, "i32-u32", other, 5, "source ABI")
    migrate("create", original, rejected, "unknown", abi, 5, "unsupported source schema")
    migrate("create", original, rejected, "i64-u32", abi, 5, "wrong integer key width")
    migrate("create", directory / "f64.mdbx", rejected, "i64-u32", abi, 3, "logical rows")
    migrate("create", original, rejected, "i32-u32", abi, 5, "source digest", "0" * 64)
    migrate("create", original, rejected, "i32-u32", abi, 1000001, "excessive row count")
    for kind, schema, count, reason in (
        ("long", "long-u32", 5, "unsupported source schema"),
        ("size", "size_t-u32", 1, "unsupported source schema"),
        ("any", "any-raw", 1, "unsupported source schema"),
        ("any-requested-tag", "any-v101-tag", 1, "unsupported source schema"),
        ("wrong-width", "i32-u32", 1, "size mismatch"),
        ("dupsort", "i32-u32", 2, "DUPSORT"),
        ("rank", "i16-u32", 1, "out-of-domain i16"),
        ("nan", "f64-u32", 1, "non-finite"),
        ("sequence", "i32-u32", 0, "DBI sequence"),
        ("canary", "i32-u32", 0, "canary metadata"),
        ("extra", "i32-u32", 0, "inventory"),
    ):
        src, _ = source(kind)
        migrate("create", src, rejected, schema, abi, count, reason)
    tagged = directory / "tagged.mdbx"
    run(probe, "tagged", tagged)
    migrate("create", tagged, rejected, "any-tagged", abi, 1, "unsupported source schema")
    if rejected.exists():
        raise RuntimeError("unexpected target after input rejection")

    zeros, _ = source("zeros")
    migrate("create", zeros, directory / "zeros", "f64-u32", abi, 2, "duplicate logical key")

    # Independently inspect old physical iteration order and logical values.
    claim = ["i32-u32", abi, digest(original), "5"]
    payload = run(exporter, original, *claim)
    header, body = payload.split(b"\n", 1)
    expected = [(0, 111), (1, 2**32 - 1), (2**31 - 1, 333), (-2**31, 222), (-1, 111)]
    if not body.endswith(b"END\n") or list(struct.iter_unpack("<iI", body[:-4])) != expected:
        raise RuntimeError("v1.0.1 key or value mismatch")
    print("v1.0.1 order:", expected)
    first = header + b"\n" + body[:8]
    for name, stream, reason in (
        ("duplicate", first + body, "duplicate logical key"),
        ("short", first, "truncated row"),
        ("trailing", payload + b"x", "trailing bytes"),
    ):
        dest = directory / name
        run(importer, "create", dest, *claim, data=stream, refused=reason)
        run(probe, "empty", dest / "data.mdbx")

    # Stop while the first row and its index are staged. No sleep races.
    interrupted = directory / "interrupted"
    with subprocess.Popen([importer, "create", interrupted, *claim],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
        try:
            process.stdin.write(first)
            process.stdin.flush()
            if process.stdout.readline().strip() != b"First row staged, not committed":
                raise RuntimeError("interruption barrier not reached")
        finally:
            process.kill()
            process.wait(timeout=10)
    run(probe, "empty", interrupted / "data.mdbx")
    migrate("verify", original, interrupted, "i32-u32", abi, 5, "metadata mismatch")
    migrate("create", original, interrupted, "i32-u32", abi, 5, "target exists")
    retry = directory / "retry"
    migrate("create", original, retry, "i32-u32", abi, 5)
    run(probe, "i32", retry / "data.mdbx")

    for action, error in (("value", "logical value"), ("index", "secondary index"),
                          ("metadata", "metadata mismatch")):
        dest = directory / action
        migrate("create", original, dest, "i32-u32", abi, 5)
        run(probe, action, dest / "data.mdbx")
        before = digest(dest / "data.mdbx")
        migrate("verify", original, dest, "i32-u32", abi, 5, error)
        if digest(dest / "data.mdbx") != before:
            raise RuntimeError("verify modified a damaged candidate")

    # Read-only cutover rehearsal: select the untouched source again.
    if run(exporter, original, *claim) != payload or digest(original) != claim[2]:
        raise RuntimeError("rollback changed historical rows")
    print("PASS: abrupt stop, empty data/index/metadata, fresh retry, read-only rollback")


with tempfile.TemporaryDirectory(prefix="migration ", dir=Path.cwd()) as isolated:
    test(Path(isolated))
