"""Build an 8 MiB HFS+ RAM root for XNU with only /dev and /sbin/launchd.

The sole executable is the pinned console test, not Apple's launchd. The
fixed layout follows hfs-627.100.6/core/hfs_format.h and newfs_hfs/makehfs.c.
No device access, mounting, external metadata, or HFS journal.
"""
import argparse
import hashlib
from pathlib import Path
from struct import pack, pack_into

INIT = "a77685ae620da4396d512800bb581e5fa28fdde77dd7a62cdf7817abb42e5e57"
BLOCK = 4096
COUNT = 2048
WHEN = 3850070400  # 2026-01-01 UTC, seconds since the HFS epoch
EXT, CAT, DATA = 2, 18, 34


def fork(start, length, clump=0):
    count = (length + BLOCK - 1) // BLOCK
    return pack(">QIIII", length, clump, count, start, count).ljust(80, b"\0")


def node(kind, height, records):
    buf = bytearray(BLOCK)
    pack_into(">IIbBHH", buf, 0, 0, 0, kind, height, len(records), 0)
    pos = 14
    for i, data in enumerate([*records, b""]):
        if pos + len(data) > BLOCK - 2 * (len(records) + 1) or pos & 1:
            raise ValueError("B-tree node overflow or alignment error")
        pack_into(">H", buf, BLOCK - 2 * (i + 1), pos)
        buf[pos:pos + len(data)] = data
        pos += len(data)
    return buf


def btree_header(leaves):
    # Both metadata trees have 16 nodes. Only the catalog has a root leaf.
    n = int(bool(leaves))
    rec = pack(">H4I2H2IHIBBI", n, n, leaves, n, n, BLOCK, 516 if n else 10,
               16, 15 - n, 0, BLOCK * 16, 0, 0xcf if n else 0, 6 if n else 2)
    bits = bytes([0xc0 if n else 0x80]).ljust(BLOCK - 14 - 106 - 128 - 8, b"\0")
    return node(1, 0, [rec.ljust(106, b"\0"), bytes(128), bits])


def catalog(length):
    records = {}
    # Directory valences exclude the directory's own thread record.
    for parent, name, cnid, valence in [(1, "Tiffany", 2, 2), (2, "dev", 16, 0),
                                         (2, "sbin", 17, 1), (17, "launchd", 18, None)]:
        file = valence is None
        typ = 2 if file else 1
        rec = pack(">HH7I", typ, 2 if file else 0, valence or 0, cnid, WHEN, WHEN, WHEN, WHEN, 0)
        rec += pack(">IIBBHI", 0, 0, 0, 0, 0o100755 if file else 0o40755, int(file))
        rec += bytes(40)
        if file:
            rec += fork(DATA, length) + bytes(80)
        records[parent, name] = rec
        records[cnid, ""] = pack(">HHIH", typ + 2, 0, parent, len(name)) + name.encode("utf-16be")
    # Only lowercase ASCII names share a parent, so this is HFS+ sort order.
    items = [pack(">HIH", 6 + 2 * len(name), parent, len(name)) + name.encode("utf-16be") + data
             for (parent, name), data in sorted(records.items())]
    return btree_header(len(items)) + node(-1, 1, items)


def build(init):
    if hashlib.sha256(init).hexdigest() != INIT:
        raise ValueError("Unexpected PID 1")
    volume = bytearray(COUNT * BLOCK)
    end = DATA + (len(init) + BLOCK - 1) // BLOCK
    # Main and alternate headers occupy reserved blocks 0 and COUNT - 1.
    header = bytearray(512)
    pack_into(">2sHI4sI", header, 0, b"H+", 4, 0x80000100, b"10.0", 0)
    pack_into(">14IQ", header, 16, WHEN, WHEN, 0, WHEN, 1, 2, BLOCK, COUNT,
              COUNT - end - 1, end, BLOCK * 16, BLOCK * 16, 19, 1, 1)
    header[104:112] = b"TIFRAM01"
    header[112:192] = fork(1, BLOCK, BLOCK)
    header[192:272] = fork(EXT, BLOCK * 16, BLOCK * 16)
    header[272:352] = fork(CAT, BLOCK * 16, BLOCK * 16)
    for where in (1024, len(volume) - 1024):
        volume[where:where + 512] = header
    for i in (*range(end), COUNT - 1):
        volume[BLOCK + i // 8] |= 0x80 >> (i % 8)
    for block, data in [(EXT, btree_header(0)), (CAT, catalog(len(init))), (DATA, init)]:
        volume[block * BLOCK:block * BLOCK + len(data)] = data
    return bytes(volume)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("init", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    data = build(args.init.read_bytes())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("xb") as f:
        f.write(data)
    print("HFS+ RAM root", len(data), "bytes SHA256", hashlib.sha256(data).hexdigest())
