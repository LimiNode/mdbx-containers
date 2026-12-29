"""Restore only the original libmdbx release metadata in the CI fixture.

libmdbx-v0.13.7.tag is the unmodified output of "git cat-file tag <OID>"
from the archived erthink/libmdbx checkout for the v1.0.1 writer. The
upstream ref is no longer advertised. Its CMake uses git describe; a
commit checkout alone produces version 0.0.0.*. Verify the archived bytes
and the entire pin chain, not the signer's identity. Never push this ref.
"""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import subprocess


RELEASE = "1cc8ab7d9f568e77f710404163305bfa951ad8aa"
PIN = "566b0f93c7c9a3bdffb8fb3dc0ce8ca42641bd72"
TREE = "7777cbdf5aa4c1ce85ff902a4c3e6170edd42495"
OID = "f49171fae0cc9784e80c9ff687d4e39f483bb446"
DIGEST = "5f10805377b0771cf020db35e90135f5b7e0dc732219018c300d47306492784a"
REF = "refs/tags/v0.13.7"


def git(root, *args, data=None):
    command = ["git", "--no-replace-objects", "-C", root, *args]
    return subprocess.check_output(command, input=data).decode("utf-8").strip()


def require(ok, message):
    if not ok:
        raise SystemExit("Historical writer: " + message)


def restore(built=None):
    for root in ("tag-src", "tag-native"):
        # Never change refs in a parent repo or a linked worktree.
        directory = Path(root) / ".git"
        require(directory.is_dir() and not directory.is_symlink() and not Path(root).is_symlink()
                and Path(git(root, "rev-parse", "--absolute-git-dir")) == directory.resolve(),
                "expected a separate checkout: " + root)
        require(not git(root, "status", "--porcelain", "--ignored", "--untracked-files=all"),
                "dirty " + root)
    require(git("tag-src", "rev-parse", "HEAD") == RELEASE, "wrong v1.0.1 commit")
    require(git("tag-src", "ls-tree", "HEAD", "--", "libs/libmdbx") ==
            f"160000 commit {PIN}\tlibs/libmdbx", "wrong gitlink")
    require(git("tag-native", "rev-parse", "HEAD") == PIN, "wrong native commit")
    require(git("tag-native", "rev-parse", "HEAD^{tree}") == TREE, "wrong native tree")

    data = Path(__file__).with_name("libmdbx-v0.13.7.tag").read_bytes()
    require(len(data) == 1405 and sha256(data).hexdigest() == DIGEST, "wrong object digest")
    require(data.startswith(f"object {PIN}\ntype commit\ntag v0.13.7\n".encode()),
            "wrong tag target or name")
    require(git("tag-native", "hash-object", "-t", "tag", "--stdin", data=data) == OID, "wrong OID")
    found = git("tag-native", "for-each-ref", "--format=%(objectname)", REF)
    if found:
        require(found == OID, "conflicting local tag")
    else:
        require(built is None, "release tag disappeared during build")
        require(git("tag-native", "hash-object", "-w", "-t", "tag", "--stdin", data=data) == OID,
                "unexpected written object")
    require(git("tag-native", "rev-parse", OID + "^{commit}") == PIN, "wrong peeled commit")
    if not found:
        # Compare-and-create only. Do not follow a symbolic ref or replace a tag.
        git("tag-native", "update-ref", "--no-deref", REF, OID, "")
    require(git("tag-native", "rev-parse", REF) == OID and
            git("tag-native", "describe", "--tags", "--exact-match", "--match=v[0-9]*") == "v0.13.7",
            "unexpected release description")
    print(f"Verified v1.0.1 writer: {PIN}, tree {TREE}, v0.13.7 object {OID}")
    if built is not None:
        metadata = json.loads(built.read_text(encoding="utf-8"))
        require(metadata["git_commit"] == PIN and metadata["git_tree"] == TREE
                and metadata["semver"] == "0.13.7", "unexpected CMake version metadata")
        print("Verified libmdbx 0.13.7, source checkouts still clean")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check-built", type=Path, help="verify only, including CMake VERSION.json")
    restore(parser.parse_args().check_built)
