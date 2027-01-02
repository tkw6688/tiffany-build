"""Build-only Tiffany SDCC1 overlay, also used by the ARM64 register model."""
from pathlib import Path

from prepare_tiffany import digest, require
from phase1_sources import git

PROBE = Path(__file__).resolve().parents[1] / "probe/emmc_ro"
FILES = {
    "bsd/dev/vince_emmc_hw.c": "31ebb03205e2d1b53f9ec73d0fe7817d3beac71da0361ebaa8bf819e1769430b",
    "bsd/dev/vince_emmc_hw.h": "33f092a68dea2b9c323708c577ba24904cbbf063bab65146a96b393c299e231c",
    "bsd/dev/vince_emmc.c": "490c775d61e70593e4672fa36070879b1e264383f9ace35787c2ea15bcb8dcef",
    "osfmk/arm64/vince_diag.c": "009b99a869474fc8fca6366a2fffeb38445a926416934d19e2aadc398a16e031",
}


def source(xnu, path):
    f = xnu / path
    require(digest(f) == FILES[path], f"Unexpected D1 input {path}")
    return f.read_text("utf-8")


def replace_once(text, old, new):
    require(text.count(old) == 1, f"Unexpected overlay context {old}")
    return text.replace(old, new)


def transport(xnu, root=False, guarded=False):
    require(not guarded or root, "Guarded writes require the p50 root")
    text = source(xnu, "bsd/dev/vince_emmc_hw.c")
    header = source(xnu, "bsd/dev/vince_emmc_hw.h")
    # No bus-width switch, DMA, multiblock transfer or partition selection.
    begin = text.index("\tr = emmc_switch(e, 183, 2);")
    end = text.index("\tresp = emmc_status(e, 2);", begin)
    text = text[:begin] + text[end:]
    text = text.replace("e->use_dma = 1;", "e->use_dma = 0;")
    for fn, args in [("emmc_write", "e lba count"), ("emmc_switch", "e ext_index value")]:
        begin = text.index("\n{", text.index("int " + fn + "("))
        end = text.index("\n}", begin)
        unused = " ".join(f"(void){arg};" for arg in args.split())
        body = unused + "\n\treturn ERR_INVAL;"
        if fn == "emmc_write" and guarded:
            body = (PROBE / "tiffany_write.inc").read_text("utf8").strip()
        text = text[:begin] + "\n{\n\t" + body + text[end:]
    read = "((idx == 8 && arg == 0) || idx == 17)"
    if root:
        read = read.replace("idx == 17", "(idx == 17 && tif_allowed_sector(arg))")
    write = "(idx == 24 && tif_armed(e) && !e->tif_cache && tif_volume_sector(arg))" if guarded else "0"
    gate = """if (data) {
        if (e->use_dma || rtype != R_R1 ||
            !((mode == (TM_READ | TM_BLKCNT) && READ_OK) || (mode == TM_BLKCNT && WRITE_OK)))
            return ERR_INVAL;
    } else if (mode || !((idx == 0 && arg == 0) ||
               (idx == 1 && arg == 0x40ff8080u) || (idx == 2 && arg == 0) ||
               ((idx == 3 || idx == 7 || idx == 13) && arg == (2u << 16)) ||
               (idx == 12 && arg == 0))) {
        return ERR_INVAL;
    }
    """
    anchor = "uint32_t inh = PS_CMD_INHIBIT"
    text = replace_once(text, anchor, gate.replace("READ_OK", read).replace("WRITE_OK", write) + anchor)
    text = replace_once(text, "if (count == 0 || count > EMMC_MAX_BLOCKS)",
                        f"if (count != 1 || e->use_dma || !(write ? {write} : {read}))")
    if guarded:
        header = "#define TIFFANY_P50_GUARDED 1\n" + replace_once(
            header, "struct emmc {", "struct emmc {\n\tuint32_t tif_write_state, tif_cache;")
        header += """
/* 0 at reset, 1 only after validating media and boot policy, 2 after I/O failure. */
static inline int tif_armed(const struct emmc *e)
{
    return __atomic_load_n(&e->tif_write_state, __ATOMIC_ACQUIRE) == 1;
}
"""
        text = replace_once(text, "e->attach_path = -1;\n\te->err_int",
                            "e->attach_path = -1;\n\te->tif_write_state = 0;\n\te->tif_cache = 1;\n\te->err_int")
        text = replace_once(text, "r = send_cmd(e, idx, arg, R_R1, mode, 1, &resp);",
                            """r = send_cmd(e, idx, arg, R_R1, mode, 1, &resp);
    if (!r && (resp & TIF_R1_FAILURE))
        r = ERR_IO;""")
    else:
        text = replace_once(text, """if (write)
					WR32(e, SD_BUF, buf[b * (EMMC_BLK / 4) + w]);
				else
					buf""", "buf")
    # An unacknowledgeable power interrupt must not extend the wait forever.
    text = replace_once(text, "static void pwr_handshake", "static int pwr_handshake")
    text = replace_once(text, "end = e->ops->us(e) + window_us;",
                        "end = e->ops->us(e) + window_us;\n\tuint64_t limit = end + 50000;")
    block = text.index("static int pwr_handshake")
    end = text.index("\n}", block)
    body = replace_once(text[block:end], "\t\treturn;", "\t\treturn 0;")
    body = replace_once(body, "if (now > end)", "if (now > limit) return ERR_TIMEOUT;\n\t\tif (now > end)")
    text = text[:block] + body + "\n\treturn 0;" + text[end:]
    for window in (2000, 30000):
        call = f"pwr_handshake(e, {window})"
        text = replace_once(text, call + ";", "if (" + call + ") { FAIL(e, ERR_TIMEOUT); }")
    require(text.count("WR32(e, SD_BUF") == int(guarded) and "emmc_switch(e," not in text, "Unsafe PIO overlay")
    result = {"vince_emmc_hw.c": text, "vince_emmc_hw.h": header}
    if root:
        result["vince_emmc_hw.c"] = '#include "tiffany_p50.h"\n' + text
        result["tiffany_p50.h"] = (PROBE / "tiffany_p50.h").read_text("utf8")
    return result


def install(xnu, root=False, guarded=False, cow=False):
    require(not cow or (root and not guarded), "RAM overlay requires the read-only p50 transport")
    files = transport(xnu, root, guarded)
    driver = source(xnu, "bsd/dev/vince_emmc.c")
    diag = source(xnu, "osfmk/arm64/vince_diag.c")
    # Retain only the pin-checked machine environment. No BSD disk methods,
    # DMA allocation, volume selection, speed tests or persistent logging.
    prefix = driver[driver.index("#if defined(VINCE)"):driver.index("#define VE_DMA_ADMA")]
    state = "static struct { struct emmc e; vm_offset_t core, gcc; } ve;\n\n"
    mmio = driver[driver.index("static void\nve_dsb"):driver.index("static void\nve_clean")]
    clock = driver[driver.index("static int\nve_set_hz"):driver.index("/* ---- bring-up")]
    for fn in ("clean", "inval"):
        clock = replace_once(clock, f"\t.{fn} = ve_{fn},\n", "")
    entry, heartbeat = "tiffany_xnu.inc", "tiffany_ro_heartbeat"
    if root:
        require(digest(xnu / "iokit/bsddev/IOKitBSDInit.cpp") ==
                "7438e7f260c2f3d860ee1f5d42eeb06b4f063fba56f1f603a24da5b8168841cc",
                "Unexpected IOFindBSDRoot source")
        entry, heartbeat = "tiffany_root.inc", "tiffany_p50_heartbeat"
        state = "static struct { vm_offset_t core, gcc; } ve;\n\n"
        for name in ("tiffany_ro_request.h", "tiffany_ro_bsd.inc"):
            files[name] = (PROBE.parent / name).read_text("utf8")
        files["tiffany_p50.inc"] = (PROBE / "tiffany_p50.inc").read_text("utf8")
        if guarded:
            files["tiffany_guarded.h"] = (PROBE / "tiffany_guarded.h").read_text("utf8")
        if cow:
            prefix = "#define TIFFANY_P50_COW 1\n" + prefix
            files["tiffany_cow.h"] = (PROBE / "tiffany_cow.h").read_text("utf8")
    files["vince_emmc.c"] = prefix + state + mmio + clock + (PROBE / entry).read_text("utf8")
    files["tiffany_metadata.h"] = (PROBE / "tiffany_metadata.h").read_text("utf8")
    files["vince_emmc_hw.c"] += "\n#define TIFFANY_RO_TRANSPORT 1\n"
    for name in ("tiffany_metadata.c", "tiffany_pio.c"):
        code = (PROBE / name).read_text("utf8")
        if root and name == "tiffany_metadata.c":
            code = replace_once(code, "if (sectors < 68", "if (sectors != TIF_CARD_SECTORS")
            code = replace_once(code, "return low >= 2 + blocks && low <= high && high < last - blocks;",
                                "return count == 52 && low == 34 && high == TIF_END - 1;")
        files["vince_emmc_hw.c"] += "\n" + code
    anchor = "vd_irq_line(unsigned int sec)\n{"
    diag = replace_once(diag, anchor, anchor + f"\n\textern void {heartbeat}(void);\n\t{heartbeat}();")
    outputs = {"osfmk/arm64/vince_diag.c": diag, **{"bsd/dev/" + k: v for k, v in files.items()}}
    label = "Tiffany COW" if cow else "Tiffany guarded" if guarded else "Tiffany RO"
    for name, text in outputs.items():
        path = xnu / name
        path.write_bytes(text.encode("utf8"))
        print(label, name, digest(path))
    git(xnu, "add", "-f", "--", *outputs)
    print(label, "tree", git(xnu, "write-tree").decode().strip(), flush=True)
