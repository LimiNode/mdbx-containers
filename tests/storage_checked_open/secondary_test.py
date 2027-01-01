"""Offline application replay. Neither binary accepts a live database here."""
import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


source, target = sys.argv[1:]
# Independently specified logical inventory. Deleted ID 2 stays absent,
# reserved sequence value 13 is not max(live ID) + 1.
expected = b"13\n1 42 5\n3 9223372036854775807 5\n7 0 8\n"


def run(binary, action, path, data=None, refusal=None):
    task = subprocess.run([binary, action, path], input=data, capture_output=True, timeout=30)
    if refusal is None:
        if task.returncode:
            raise RuntimeError(f"{action} failed: {task.stderr!r}")
    elif task.returncode != 1 or refusal not in task.stderr:
        raise RuntimeError(f"{action}: expected {refusal!r}; got {task.returncode}, {task.stderr!r}")
    return task.stdout.replace(b"\r\n", b"\n")


def digest(path):
    return hashlib.sha256(path.read_bytes()).digest()


with tempfile.TemporaryDirectory(prefix="secondary-", dir=".") as scratch:
    root = Path(scratch).resolve()
    frozen, backup = root / "frozen.mdbx", root / "backup.mdbx"
    run(source, "seed", frozen)
    before = digest(frozen)
    shutil.copyfile(frozen, backup)
    run(target, "legacy", backup)
    transfer = run(source, "export", backup)
    if transfer != expected:
        raise RuntimeError("legacy records differ from the application inventory")

    stale = root / "stale.mdbx"
    run(source, "stale", stale)
    run(source, "export", stale, refusal=b"wrong historical reference")

    # Fail after an earlier insertion. Never publish or reuse an interrupted
    # candidate, even if its empty schema is valid and opens as Checked.
    interrupted = root / "interrupted.mdbx"
    duplicate = transfer.replace(b"9223372036854775807", b"42")
    run(target, "create", interrupted, duplicate, b"duplicate reference")
    run(target, "aborted", interrupted)

    new = root / "new.mdbx"
    run(target, "create", new, transfer)
    run(target, "verify", new, expected)
    run(target, "verify", new, expected.replace(b"13\n", b"8\n"), b"incomplete migration")
    run(target, "verify", new, expected.replace(b"42", b"41"), b"row mismatch")

    # All instances are stopped. Each generation selects an executable and
    # a closed store together. Only the selector is replaced, never a live
    # MDBX file. This tests atomic visibility, not power-loss durability.
    generations = {"legacy": (source, backup), "checked": (target, new)}
    active = root / "active"
    pending = root / "pending"
    active.write_text("legacy", encoding="ascii")

    def selected():
        return generations[active.read_text(encoding="ascii")]

    pending.write_text("checked", encoding="ascii")
    if selected() != (source, backup):
        raise RuntimeError("unpublished generation selected")
    pending.replace(active)
    binary, store = selected()
    run(binary, "verify", store, expected)
    # Roll back before any writes to the new generation.
    pending.write_text("legacy", encoding="ascii")
    pending.replace(active)
    binary, store = selected()
    if run(binary, "export", store) != expected or digest(backup) != before or digest(frozen) != before:
        raise RuntimeError("rollback copy or original changed")
    print("verified source, rebuild, duplicate refusal, group multiplicity, cutover, rollback and reopen")
