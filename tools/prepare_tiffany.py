"""Materialize the pinned D1 sources and patch series in a new build directory."""

import argparse
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

from phase1_sources import git, LOCK, PIN, PROJECTS, verify

D1 = "9c3f0722bf7439393b9ccd738c43e82bb04c4ae1"
SOURCE_TREE = "d485b670c81bce2335a93c82e8519013b45b2240"  # before SDK headers
SDK_HEADER = "848b421facded3124edb3d1a86f7270001dcee2df6a1c10edbf868ef90f75937"
# These five inputs were rejected in the D1 source sequence. An unexpected
# success is a change in the build too. Never skip other failures.
REJECT = {
    "1009-casuarina-sdm632-port.patch": "bsd/dev/vince_input.c",
    "TrustCache.patch": "EXTERNAL_HEADERS/TrustCache/API.h",
    "iobuffermemd_monterey.patch": "iokit/Kernel/IOBufferMemoryDescriptor.cpp",
    "skywalk_sonoma.patch": "bsd/skywalk/packet/os_packet.h",
    "syntax_checker_sonoma.patch": "tools/lldbmacros/core/syntax_checker.py",
}


def require(ok, message):
    if not ok:
        raise ValueError(message)


def digest(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def checkout(target, source, ref, commit, tag=None):
    target.mkdir()
    git(target, "init", "-q")
    git(target, "config", "core.autocrlf", "false")
    git(target, "config", "core.longpaths", "true")
    dest = "refs/tags/" + tag if tag else PIN
    git(target, "fetch", "-q", "--depth=1", "--no-tags", str(source), f"{ref}:{dest}")
    git(target, "checkout", "-q", "--detach", dest)
    require(git(target, "rev-parse", "HEAD").decode().strip() == commit, target)


def stage(xnu, fork):
    # Run only the pinned Python source transformations, using already verified
    # checkouts in place of the shell wrappers' network clones.
    sources = (
        ("0019-stage-libpthread.sh", "libpthread", "bsd/pthread/sweet_libpthread"),
        ("0020-stage-bearssl.sh", None, "libkern/crypto/sweet_bearssl"),
        ("0026-stage-hfs.sh", "hfs", "bsd/sweet_hfs"),
    )
    for script, repo, output in sources:
        require(not (xnu / output).exists(), output)
        if repo:
            original = (fork / "patches" / script).read_bytes()
            body = original.split(b"<<'PY'\n", 1)[1].split(b"\nPY\n", 1)[0]
            subprocess.run([sys.executable, "-I", "-B", "-X", "utf8", "-", xnu.parent / repo],
                           cwd=xnu, input=body, check=True)
            for name in ("kern/kern_synch.c", "kern/kern_trace.h", "kern/kern_support.c",
                         "core/hfs_iokit.h"):
                file = xnu / output / name
                if file.exists() and sys.platform == "win32":
                    file.write_bytes(file.read_bytes().replace(b"\r\n", b"\n"))
        else:
            package = fork / "vendor/sweet_bearssl.tgz"
            require(digest(package) == "2fd3d99ec79c15310d8acebcb27ef5f4dbd40456ff21009afee4e311dc624e27",
                    "Unexpected vendor archive")
            with tarfile.open(package) as archive:
                for member in archive:
                    if member.isdir():
                        continue
                    rel = Path(member.name).relative_to("sweet_bearssl")
                    require(member.isfile() and not rel.is_absolute() and ".." not in rel.parts, rel)
                    file = xnu / output / rel
                    file.parent.mkdir(parents=True, exist_ok=True)
                    with file.open("xb") as dst:
                        shutil.copyfileobj(archive.extractfile(member), dst)
        git(xnu, "add", "-f", "--", output)
        if repo == "hfs":
            git(xnu, "update-index", "--chmod=+x", output + "/core/install",
                output + "/core/mk-root.sh")
        print("Staged", script, git(xnu, "write-tree").decode().strip(), flush=True)


def apply_series(xnu, fork, log):
    patches = list((xnu.parent / "patches").glob("*.patch")) + list((fork / "patches").glob("*.patch"))
    names = {file.name for file in patches}
    require(len(names) == len(patches) == 260 and names >= REJECT.keys(), "Wrong patch inventory")
    before = git(xnu, "write-tree").decode().strip()
    ordered = sorted(patches, key=lambda f: f.name.lower())
    decisions = [[f.name, int(f.name in REJECT)] for f in ordered]
    historical = "fa67f10126342dd5dc0ab0a22b911bc765dddd3cc0ca10211cd7d9d17e892f11"
    require(hashlib.sha256(json.dumps(decisions, separators=(",", ":")).encode()).hexdigest()
            == historical, "D1 patch order or decisions changed")
    with log.open("x", encoding="utf-8", newline="\n") as fp:
        for file in ordered:
            check = subprocess.run(["git", "-C", xnu, "apply", "--index", "--check", file],
                                   capture_output=True)
            error = check.stderr.decode(errors="replace").strip()
            if file.name in REJECT:
                require(check.returncode == 1 and REJECT[file.name] in error,
                        f"Changed rejection: {file.name} {error}")
                print("Expected rejection", file.name, flush=True)
            else:
                require(check.returncode == 0, f"Patch failed: {file.name} {error}")
                git(xnu, "apply", "--index", "--whitespace=nowarn", str(file))
            after = git(xnu, "write-tree").decode().strip()
            record = dict(file=file.name, sha256=digest(file), rc=check.returncode,
                          before=before, after=after, diagnostic=error)
            print(json.dumps(record, sort_keys=True), file=fp, flush=True)
            before = after
    require(before == SOURCE_TREE, f"Unexpected patched tree: {before}")
    print("255 applied, 5 expected rejections. Source tree", before, flush=True)


def builder(dxb):
    path = dxb / "build.sh"
    text = path.read_text(encoding="utf-8")
    # All sources and dependencies are provisioned before starting this script.
    for old, new in [
        ('ARCHS="x86_64 arm64e" VALID_ARCHS="x86_64 arm64e"',
         'ARCHS="arm64" VALID_ARCHS="arm64" OTHER_CFLAGS="-mkernel -nostdinc -Wno-packed -mcpu=cortex-a53"'),
        ("    install_deps\n", '    test -d "$KDKROOT/System/Library/KernelSupport"\n'),
        ("    get_xnu\n    patches\n", ""),
    ]:
        require(text.count(old) == 1, f"DXB drift: {old}")
        text = text.replace(old, new)
    file = dxb / "build-tiffany.sh"
    file.write_bytes(text.encode())
    print("Builder SHA256", digest(file))


def configure_availability(xnu):
    # Some public SDKs do not carry Apple's internal availability.pl. Use the
    # copy shipped in the matching open-source distribution, without editing Xcode.
    script = xnu / "bsd/sys/make_symbol_aliasing.sh"
    text = script.read_bytes()
    old = b'AVAILABILITY_PL="${SDKROOT}/${DRIVERKITROOT}/usr/local/libexec/availability.pl"'
    require(text.count(old) == 1, "Changed availability generator")
    replacement = b'AVAILABILITY_PL="$(dirname "$0")/../../../AvailabilityVersions/availability.pl"'
    script.write_bytes(text.replace(old, replacement))
    git(xnu, "add", "bsd/sys/make_symbol_aliasing.sh")
    print("Symbol alias generator SHA256", digest(script))


def prepare(root, sources, fork_repo, header):
    root.mkdir(parents=True, exist_ok=False)
    pins = json.loads(LOCK.read_bytes())
    verify(sources)
    dxb = root / "dxb"
    fork = root / "fork"
    checkout(fork, fork_repo, D1, D1)
    require(git(fork, "rev-parse", "HEAD:xnu").strip() == b"dd38a71ef06f9a67155360efdb66c58a0c027f11",
            "Wrong fork source tree")
    checkout(dxb, sources / "dxb.git", PIN, pins["dxb"]["commit"])
    for name in PROJECTS:
        checkout(dxb / name, sources / (name + ".git"), PIN, pins[name]["commit"], pins[name]["tag"])
    xnu = dxb / "xnu"
    stage(xnu, fork / "xnu")
    apply_series(xnu, fork / "xnu", root / "patches.jsonl")
    if header is None:
        print("Source replay only. No build script generated.")
        return
    require(digest(header) == SDK_HEADER, "SDK header mismatch")
    configure_availability(xnu)
    for sub in ("bsd/pthread/sweet_libpthread", "bsd/sweet_hfs"):
        shutil.copyfile(header, xnu / sub / "TargetConditionals.h")
        git(xnu, "add", "-f", sub + "/TargetConditionals.h")
    print("Build source tree", git(xnu, "write-tree").decode().strip())
    builder(dxb)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("sources", type=Path)
    parser.add_argument("--fork", default="https://github.com/tkw6688/ios-casuarina.git")
    parser.add_argument("--header", type=Path, help="TargetConditionals.h from Xcode 16.4")
    args = parser.parse_args()
    prepare(args.root.resolve(), args.sources.resolve(), args.fork, args.header)
