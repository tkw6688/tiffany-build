"""Materialize the pinned D1 sources and patch series in a new build directory."""

import argparse
import hashlib
import json
import re
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile

from phase1_sources import git, LOCK, PIN, PROJECTS, verify

D1 = "9c3f0722bf7439393b9ccd738c43e82bb04c4ae1"
SOURCE_TREE = "a7c7e2b9bee74d59cbf0cbe9a2c20329210721c6"  # including DXB edits, before SDK headers
SDK_HEADERS = {
    "16.0": "87e7e168d3f1662368286876effa217f326fc65e7f90d2713d31fd431bcbc2ec",
    "16.4": "848b421facded3124edb3d1a86f7270001dcee2df6a1c10edbf868ef90f75937",
}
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
        ('make install -j8 VERBOSE=YES "${CTF_TOOL_OVERRIDES[@]}" SDKROOT=macosx',
         'make install -k -j8 VERBOSE=YES "${CTF_TOOL_OVERRIDES[@]}" SDKROOT=macosx'),
    ]:
        require(text.count(old) == 1, f"DXB drift: {old}")
        text = text.replace(old, new)
    file = dxb / "build-tiffany.sh"
    file.write_bytes(text.encode())
    print("Builder SHA256", digest(file))


def dxb_prelude(xnu):
    # The pinned patches() function rewrites four files before the stage
    # scripts. Execute its six literal sed expressions without invoking a shell.
    script = xnu.parent / "build.sh"
    require(digest(script) == "a3e01bea6aa34cd983aa809a005913ec0844c54ff4cf7eeeec5cd0f82618f01f",
            "Unexpected DXB build script")
    block = script.read_text(encoding="utf-8").split("\npatches() {\n", 1)[1].split(
        "    # Don't apply patches", 1)[0]
    changes = re.findall(r"""^    sed -i '' '([^']+)' "\$\{WORK_DIR\}/xnu/([^"]+)"$""",
                         block, re.M)
    require(len(changes) == 6, "Missing DXB preprocessing rules")
    sed = shutil.which("sed")
    if not sed and sys.platform == "win32":
        sed = Path(shutil.which("git")).resolve().parents[1] / "usr/bin/sed.exe"
    require(sed, "sed is required for DXB source preparation")
    for expression, relative in changes:
        path = xnu / relative
        before = path.read_bytes()
        # Git for Windows' MSYS argument conversion can strip embedded quotes.
        if sys.platform == "win32":
            args, data = [sed, "-f", "-", path.as_posix()], (expression + "\n").encode()
        else:
            args, data = [sed, "-e", expression], before
        after = subprocess.run(args, input=data, stdout=subprocess.PIPE, check=True).stdout
        require(before != after, f"DXB substitution missed {relative}")
        path.write_bytes(after)
        git(xnu, "add", "--", relative)
        print("DXB", relative, digest(path))
    print("DXB prelude tree", git(xnu, "write-tree").decode().strip(), flush=True)


def adapt_iig_164(xnu):
    # Xcode 16.4 iig expects the kernel-only message pointer in IORPC.
    # Match the field layout of Apple's xnu-11417.121.6. Keep 8796's parsing
    # and validation. Both entry paths already have a validated message.
    paths = ("iokit/DriverKit/IORPC.h", "iokit/IOKit/IORPC.h",
             "iokit/Kernel/IOUserServer.cpp")
    for path in paths:
        file = xnu / path
        data = file.read_bytes()
        require(b"kernelContent" not in data, f"IORPC already updated: {path}")
        if path.endswith(".h"):
            old = b"\tuint32_t           replySize;\n};\ntypedef struct IORPC IORPC;"
            new = (b"\tuint32_t           replySize;\n#ifdef KERNEL\n"
                   b"\tIORPCMessage *kernelContent;\n#endif\n};\ntypedef struct IORPC IORPC;")
            require(data.count(old) == 1, f"Unexpected IORPC layout: {path}")
            data = data.replace(old, new)
        else:
            init = b".replySize = replyAlloc };"
            trap = b"\trpc.sendSize  = mach->msgh.msgh_size;\n"
            require(data.count(init) == data.count(trap) == 1, "Changed IORPC constructors")
            data = data.replace(init, b".replySize = replyAlloc, .kernelContent = message };")
            data = data.replace(trap, trap + b"\trpc.kernelContent = message;\n")
        file.write_bytes(data)
        print("Xcode 16.4 iig", path, digest(file))
    git(xnu, "add", "--", *paths)
    print("Xcode 16.4 compatibility tree", git(xnu, "write-tree").decode().strip())


def prepare(root, sources, fork_repo, header, xcode=None, profile="d1"):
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
    dxb_prelude(xnu)
    stage(xnu, fork / "xnu")
    apply_series(xnu, fork / "xnu", root / "patches.jsonl")
    if profile in ("emmc-ro", "emmc-root", "emmc-guarded", "emmc-cow", "emmc-r1"):
        from tiffany_emmc import install
        install(xnu, root=profile != "emmc-ro", guarded=profile == "emmc-guarded",
                cow=profile in ("emmc-cow", "emmc-r1"))
        if profile == "emmc-r1":
            from tiffany_r1 import install_trace
            install_trace(xnu)
    elif profile in ("sd-ro", "sd-root"):
        from tiffany_sd import install
        install(xnu, root=profile == "sd-root")
    if header is None:
        print("Source replay only. No build script generated.")
        return
    require(xcode in ("16.0", "16.4"), "Select the toolchain for this SDK")
    sdk_digest = digest(header)
    print("TargetConditionals.h SHA256", xcode, sdk_digest, flush=True)
    require(sdk_digest == SDK_HEADERS[xcode], f"Xcode {xcode} SDK header mismatch")
    if xcode == "16.4":
        adapt_iig_164(xnu)
    else:
        sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True)
        require(header.samefile(Path(sdk.strip()) / "usr/include/TargetConditionals.h"),
                "Header outside selected SDK")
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
    parser.add_argument("--xcode", choices=("16.0", "16.4"))
    parser.add_argument("--profile", choices=("d1", "emmc-ro", "sd-ro", "sd-root", "emmc-root", "emmc-guarded", "emmc-cow", "emmc-r1"), default="d1")
    parser.add_argument("--header", type=Path, help="TargetConditionals.h from the selected Xcode")
    args = parser.parse_args()
    prepare(args.root.resolve(), args.sources.resolve(), args.fork, args.header, args.xcode, args.profile)
