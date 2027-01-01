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


def transport(xnu):
    text = source(xnu, "bsd/dev/vince_emmc_hw.c")
    header = source(xnu, "bsd/dev/vince_emmc_hw.h")
    # No bus-width switch. Truncate two unsupported public interfaces to
    # errors so even an accidental direct call cannot reach the controller.
    begin = text.index("\tr = emmc_switch(e, 183, 2);")
    end = text.index("\tresp = emmc_status(e, 2);", begin)
    text = text[:begin] + text[end:]
    text = text.replace("e->use_dma = 1;", "e->use_dma = 0;")
    for fn, args in [("emmc_write", "e lba count"), ("emmc_switch", "e ext_index value")]:
        begin = text.index("\n{", text.index("int " + fn + "("))
        end = text.index("\n}", begin)
        unused = " ".join(f"(void){arg};" for arg in args.split())
        text = text[:begin] + "\n{\n\t" + unused + "\n\treturn ERR_INVAL;" + text[end:]
    gate = """if (data) {
        if (mode != (TM_READ | TM_BLKCNT) || !((idx == 8 && arg == 0) || idx == 17))
            return ERR_INVAL;
    } else if (mode || !((idx == 0 && arg == 0) ||
               (idx == 1 && arg == 0x40ff8080u) || (idx == 2 && arg == 0) ||
               ((idx == 3 || idx == 7 || idx == 13) && arg == (2u << 16)) ||
               (idx == 12 && arg == 0))) {
        return ERR_INVAL;
    }
    """
    anchor = "uint32_t inh = PS_CMD_INHIBIT"
    text = replace_once(text, anchor, gate + anchor)
    text = replace_once(text, "if (count == 0 || count > EMMC_MAX_BLOCKS)",
                        "if (write || count != 1 || e->use_dma || (idx != 8 && idx != 17))")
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
    require("WR32(e, SD_BUF" not in text and "emmc_switch(e," not in text, "Unsafe PIO overlay")
    return {"vince_emmc_hw.c": text, "vince_emmc_hw.h": header}


def install(xnu):
    files = transport(xnu)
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
    files["vince_emmc.c"] = prefix + state + mmio + clock + (PROBE / "tiffany_xnu.inc").read_text("utf8")
    files["tiffany_metadata.h"] = (PROBE / "tiffany_metadata.h").read_text("utf8")
    files["vince_emmc_hw.c"] += "\n#define TIFFANY_RO_TRANSPORT 1\n"
    for name in ("tiffany_metadata.c", "tiffany_pio.c"):
        files["vince_emmc_hw.c"] += "\n" + (PROBE / name).read_text("utf8")
    anchor = "vd_irq_line(unsigned int sec)\n{"
    diag = replace_once(diag, anchor, anchor + "\n\textern void tiffany_ro_heartbeat(void);\n"
                        "\ttiffany_ro_heartbeat();")
    outputs = {"osfmk/arm64/vince_diag.c": diag, **{"bsd/dev/" + k: v for k, v in files.items()}}
    for name, text in outputs.items():
        path = xnu / name
        path.write_bytes(text.encode("utf8"))
        print("Tiffany RO", name, digest(path))
    git(xnu, "add", "-f", "--", *outputs)
    print("Tiffany RO tree", git(xnu, "write-tree").decode().strip(), flush=True)
