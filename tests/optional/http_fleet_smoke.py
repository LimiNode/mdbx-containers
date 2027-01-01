"""Isolated manual-node lifecycle and negative peer checks for the real examples."""
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time


fleet, backup = map(Path, sys.argv[1:])
host = "127.0.0.1"
with tempfile.TemporaryDirectory(dir=".") as scratch, socket.socket() as offline:
    root = Path(scratch)
    offline.bind((host, 0))  # Keep the peer port unavailable, not a random service.
    peer_port = str(offline.getsockname()[1])

    def node(fresh, *, eof=False, name="manual.mdbx"):
        with socket.socket() as local:
            local.bind((host, 0))
            port = str(local.getsockname()[1])
        command = [fleet.resolve(), "node", "A", host, port, name, "16", "208",
                   host, peer_port, "32", "0", str(fresh)]
        with subprocess.Popen(command, cwd=root, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT) as child:
            try:
                # The closed peer must actually be tried, not just configured.
                until = time.monotonic() + 8
                while child.poll() is None and time.monotonic() < until:
                    try:
                        with socket.create_connection((host, int(port)), timeout=0.1):
                            time.sleep(0.3)
                            break
                    except OSError:
                        time.sleep(0.03)
                out, _ = child.communicate(input=b"" if eof else b"stop\n", timeout=8)
            except subprocess.TimeoutExpired:
                child.kill()
                child.communicate()
                raise
            if child.returncode != 1:
                raise RuntimeError(f"unavailable peer or occupied path returned {child.returncode}: {out}")
            return out

    db = root / "manual.mdbx"
    for fresh, eof in [(1, False), (0, True), (0, False)]:
        output = node(fresh, eof=eof)
        if not db.is_file() or not db.stat().st_size or b"pull warning:" not in output or \
                b"stopped local=0 recent_peer=0" not in output:
            raise RuntimeError(f"missing DB, warning or shutdown after fresh={fresh}: {output}")
    before = db.read_bytes()
    if b"FAIL:" not in node(1) or db.read_bytes() != before:
        raise RuntimeError("fresh node replaced an existing environment")
    if b"FAIL:" not in node(0, name="absent.mdbx") or (root / "absent.mdbx").exists():
        raise RuntimeError("reopen created a missing environment")
    sentinels = [root / f"backup_basic_{part}.mdbx" for part in ("source", "target")]
    for path in sentinels:
        path.write_bytes(b"untouched")
    subprocess.run([backup.resolve()], cwd=root, timeout=10, check=True)
    if any(path.read_bytes() != b"untouched" for path in sentinels):
        raise RuntimeError("backup example overwrote a pre-existing path")
    if list(root.glob("mdbxc-demo-*")):
        raise RuntimeError("temporary example directory leaked")
    print("verified manual stop/EOF, unavailable peer, non-overwrite and private backup")
