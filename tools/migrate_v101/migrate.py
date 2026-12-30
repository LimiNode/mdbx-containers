"""Convert a frozen single-map v1.0.1 copy; never switch application paths."""

import argparse
from hashlib import sha256
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory


def fingerprint(source):
    digest = sha256()
    with source.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def check_records(stream, schema, count, expected):
    # Compare against an independent application inventory. A hash of the
    # file alone cannot distinguish equally wide key types or a bad decoder.
    _, separator, body = stream.partition(b"\n")
    if not separator or not body.endswith(b"END\n"):
        raise ValueError("incomplete export")
    body = body[:-4]
    width = len(body) // count if count else 1
    if (count and width not in (6, 8, 12)) or width * count != len(body):
        raise ValueError("invalid record width or count")
    digest = sha256(f"rows/1 {schema}\n".encode("ascii"))
    for row in sorted(body[i:i + width] for i in range(0, len(body), width)):
        digest.update(row)
    if digest.hexdigest() != expected:
        raise ValueError("logical rows differ from the external inventory")


def migrate(args):
    source = args.source.resolve(strict=True)
    target = args.target.parent.resolve(strict=True) / args.target.name
    if not source.is_file() or source == target.resolve():
        raise ValueError("use a regular source file and a separate target directory")
    if args.command == "create" and (target.exists() or target.is_symlink()):
        raise ValueError("target exists; never reuse an initialization path")
    if sys.platform == "win32" and not str(target).isascii():
        raise ValueError("use an ASCII candidate path with the MinGW tools")
    if args.command == "verify":
        data = target / "data.mdbx"
        lock = target / "data.mdbx-lck"
        if (target.is_symlink() or data.is_symlink() or lock.is_symlink()
                or not data.is_file() or data.samefile(source)
                or (lock.exists() and (not lock.is_file() or lock.stat().st_nlink != 1 or lock.samefile(source)))):
            raise ValueError("missing or aliased candidate")
    suffix = ".exe" if sys.platform == "win32" else ""
    exporter = args.bin_dir.resolve(strict=True) / ("mdbxc_v101_export" + suffix)
    importer = args.bin_dir.resolve(strict=True) / ("mdbxc_checked_import" + suffix)
    claim = [args.schema, args.abi, args.digest, args.count]

    # Even MDBX_RDONLY may use a writable lock file. Isolate that side effect
    # and keep the original completely outside the native processes.
    with TemporaryDirectory(prefix="v101-", dir=target.parent) as scratch:
        copy = Path(scratch) / "snapshot.mdbx"
        shutil.copyfile(source, copy)
        if fingerprint(copy) != args.digest:
            raise ValueError("source digest differs from the external inventory")
        # Fixed scalar rows, at most 12 MB. Never pipe a partial or failed
        # export into a writer. Repeat in new processes for independent readback.
        for action in (["create", "verify"] if args.command == "create" else ["verify"]):
            rows = subprocess.run([exporter, copy, *claim], stdout=subprocess.PIPE, check=True).stdout
            check_records(rows, args.schema, int(args.count), args.rows_digest)
            subprocess.run([importer, action, target, *claim], input=rows, check=True)
    if fingerprint(source) != args.digest:
        raise ValueError("source changed during transfer; do not use this candidate")
    print("Verified against frozen source:", args.digest, "candidate:", target / "data.mdbx")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bin-dir", required=True, type=Path, help="directory containing both built executables")
    parser.add_argument("command", choices=["create", "verify"])
    parser.add_argument("source", type=Path, help="offline v1.0.1 single-file copy with only the rows DBI")
    parser.add_argument("target", type=Path, help="new directory for create; candidate directory for verify")
    parser.add_argument("schema", help="attested key/value types: i16-u32, i32-u32, i64-u32 or f64-u32")
    parser.add_argument("abi", help="attested source ABI: LE-LP64 or LE-LLP64")
    parser.add_argument("count", help="attested row count (0..1000000)")
    parser.add_argument("digest", help="SHA-256 of that file from the same external inventory")
    parser.add_argument("rows_digest", help="independent SHA-256 of the typed logical records (see guide)")
    args = parser.parse_args()
    try:
        migrate(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print("Not approved for cutover:", error, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
