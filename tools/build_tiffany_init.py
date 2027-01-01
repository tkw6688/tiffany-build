"""Make the tiny static PID 1 used only for the Tiffany md0 experiment."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from prepare_tiffany import D1
from prepare_tiffany import require

FORK = Path(__file__).resolve().parents[1] / "local/ios-casuarina"


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def run(tool, *args):
    if sys.platform == "darwin":
        return subprocess.check_output(["xcrun", tool, *args])
    from build_probe import run as ndk_run
    return ndk_run(tool, *args)


def build(output, fork=FORK):
    inputs = {"mkinit.py": "83952623da14b7685d1ec08f71bb29f90005cda7",
              "sweet-init.S": "52cb55985936ae838a90e58f2389bc2609b2c363"}
    sources = {}
    for name, ref in inputs.items():
        obj = D1 + ":tools/" + name
        cmd = ["git", "-C", fork]
        require(subprocess.check_output([*cmd, "rev-parse", obj]).decode().strip() == ref, name)
        sources[name] = subprocess.check_output([*cmd, "cat-file", "blob", ref])
    with tempfile.TemporaryDirectory(prefix="tiffany-init-") as tmp:
        root = Path(tmp)
        script = root / "mkinit.py"
        script.write_bytes(sources["mkinit.py"])
        assembly = root / "init.S"
        # Make it possible to distinguish the PID 1 console output from other boards.
        assembly.write_bytes(sources["sweet-init.S"].replace(b"SWEET userspace", b"TIFFANY userspace")
                             .replace(b"SWEET init", b"TIFFANY init"))
        obj = root / "init.o"
        init = root / "init"
        run("clang", "-target", "arm64-apple-ios16.0", "-c", assembly, "-o", obj)
        subprocess.run([sys.executable, "-B", "-I", "-S", script, obj, init], check=True)
        data = init.read_bytes()
        require(b"TIFFANY userspace: init running as PID " in data and b"TIFFANY init: still alive" in data,
                "Missing console messages")
        report = dict(commit=D1, blobs=inputs, compiler=run("clang", "--version").decode().splitlines()[0],
                      assembly=sha256(assembly.read_bytes()), object=sha256(obj.read_bytes()),
                      init=sha256(data), size=len(data))
        output.mkdir(parents=True, exist_ok=False)
        (output / "init").write_bytes(data)
        (output / "inputs.json").write_bytes((json.dumps(report, indent=2) + "\n").encode())
        print(report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--fork", type=Path, default=FORK)
    args = parser.parse_args()
    build(args.output, args.fork)
