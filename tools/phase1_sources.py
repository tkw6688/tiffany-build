"""Verify Phase 1 public source inputs in bare Git repositories. No builds."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

LOCK = Path(__file__).resolve().parents[1] / "manifests/phase1-sources.json"
PIN = "refs/inputs/pin"
PROJECTS = ("xnu", "bootstrap_cmds", "dtrace", "AvailabilityVersions",
            "Libsystem", "libplatform", "libdispatch", "libpthread", "hfs")
REPOS = {"dxb": "blacktop/darwin-xnu-build", "release": "apple-oss-distributions/distribution-macOS"}
REPOS.update({name: f"apple-oss-distributions/{name}" for name in PROJECTS})


def git(repo, *args, data=b""):
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    env.update(GIT_TERMINAL_PROMPT="0", GIT_NO_REPLACE_OBJECTS="1",
               GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM="1", LC_ALL="C")
    return subprocess.run(["git", "-C", repo, *args], input=data, check=True,
                          stdout=subprocess.PIPE, env=env).stdout


def fetch(repo, project, record):
    repo.mkdir()
    git(repo, "init", "--quiet", "--bare", "--object-format=sha1")
    # The two staging scripts fetch libpthread and hfs by commit, not tag.
    ref = "refs/tags/" + record["tag"] if "tag_object" in record else record["commit"]
    git(repo, "-c", "fetch.fsckObjects=true", "fetch", "--quiet", "--no-tags",
        "--depth=1", f"https://github.com/{project}.git", f"{ref}:{PIN}")


def snapshot(repo):
    """Hash modes, paths, Git IDs, lengths and raw blobs without a checkout."""
    if not repo.is_dir():
        raise FileNotFoundError(f"Missing source repository: {repo}")
    if git(repo, "rev-parse", "--is-bare-repository").strip() != b"true":
        raise ValueError(f"Not a bare Git repository: {repo}")
    git(repo, "fsck", "--no-dangling", "--no-reflogs", PIN)
    ref, commit, tree = git(repo, "rev-parse", PIN, PIN + "^{commit}",
                            PIN + "^{tree}").decode("ascii").splitlines()
    listing = git(repo, "ls-tree", "-r", "-z", tree)
    ids = []
    for row in listing.rstrip(b"\0").split(b"\0"):
        mode, kind, oid = row.split(b"\t", 1)[0].split()
        if mode == b"160000" and kind == b"commit":
            # distribution-macOS pins projects by gitlink. Hash the link in
            # listing and verify the nine selected source trees separately.
            continue
        if kind != b"blob":
            raise ValueError(f"Unsupported entry: {row!r}")
        ids.append(oid)
    digest = hashlib.sha256(listing)
    for start in range(0, len(ids), 512):
        batch = b"\n".join(ids[start:start + 512]) + b"\n"
        digest.update(git(repo, "cat-file", "--batch", data=batch))
    result = {"commit": commit, "tree": tree, "files": len(ids),
              "content_sha256": digest.hexdigest()}
    if ref != commit:
        result["tag_object"] = ref
    return result


def verify(root, download=False):
    lock = json.loads(LOCK.read_text(encoding="utf-8"))
    if set(lock) != set(REPOS):
        raise ValueError("Unexpected project list")
    if download:
        root.mkdir(parents=True, exist_ok=False)
    for name, project in REPOS.items():
        repo = root / (name + ".git")
        record = lock[name]
        if download:
            fetch(repo, project, record)
        expected = {k: v for k, v in record.items() if k not in ("tag", "sha256")}
        if snapshot(repo) != expected:
            raise ValueError(f"{name}: Git identity or source content changed")
        for path, digest in record.get("sha256", {}).items():
            data = git(repo, "show", f"{PIN}:{path}")
            if hashlib.sha256(data).hexdigest() != digest:
                raise ValueError(f"{name}: digest mismatch for {path}")
        print(f"{name} {record['commit']} OK", flush=True)

    release = json.loads(git(root / "release.git", "show", PIN + ":release.json"))
    links = git(root / "release.git", "ls-tree", PIN, "--", *PROJECTS).splitlines()
    for name in PROJECTS:
        tags = [p["tag"] for p in release["projects"] if p["project"] == name]
        if tags != [lock[name]["tag"]]:
            raise ValueError(f"{name}: release.json tag mismatch")
        expected_link = f"160000 commit {lock[name]['commit']}\t{name}".encode("ascii")
        if expected_link not in links:
            raise ValueError(f"{name}: distribution gitlink mismatch")
    print(f"Verified {len(lock)} source trees. Xcode, KDK and fork inputs are separate.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="isolated directory for the bare repositories")
    parser.add_argument("--fetch", action="store_true",
                        help="fetch from public GitHub into a NEW directory before checking")
    args = parser.parse_args()
    try:
        verify(args.root, args.fetch)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"Source verification failed: {error}")
