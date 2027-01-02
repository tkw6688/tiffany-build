"""Compile the Tiffany SDCC2 PIO driver in place of the internal disk driver."""
import hashlib
from pathlib import Path

from phase1_sources import git
from prepare_tiffany import require, digest
from tiffany_emmc import source, replace_once

PROBE = Path(__file__).resolve().parents[1] / "probe"
RO = PROBE / "sdcc2_ro"


def pinned(name, sha):
    data = (PROBE / name).read_text("utf8")
    require(hashlib.sha256(data.encode()).hexdigest() == sha, name)
    return data


def board():
    original = pinned("sdcc2_board.c", "643b770b9d0b9e12532a322f3d5b52a690af315629e1045edc2fd933805644e4")
    # Reuse only the SDCC2 branches, RCG and pad hooks. No GPIO page needed.
    a = original.index("static inline void sd_barrier")
    b = original.index("/* Read-only sample of GPIO133")
    c = original.index("/* SDC2 card-slot pad bias")
    code = original[a:b] + original[c:]
    code = code.replace("(uintptr_t)(SDCC2_HC_PA + off)", "(sd_core_va + SDCC2_HC_OFF + off)")
    code = code.replace("(uintptr_t)(SDCC2_CORE_PA + off)", "(sd_core_va + off)")
    code = code.replace("(uintptr_t)a", "sd_addr(a)")
    code = replace_once(code, "uint64_t t = ticks();",
                        'uint64_t t; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t));')
    require("uintptr_t" not in code and code.count("sd_core_va +") == 8, "Unmapped access")
    return """
static vm_offset_t sd_core_va, sd_clock_va, sd_pad_va;
static inline vm_offset_t sd_addr(uint32_t pa)
{
    if (pa == SDCC2_PAD_PA)
        return sd_pad_va;
    if (pa < SDCC2_GCC_BCR || pa > SDCC2_GCC_AHB_CBCR || (pa & 3))
        panic("TIFFANY SD invalid clock offset");
    return sd_clock_va + (pa - SDCC2_GCC_BCR);
}
""" + code


def transport(root=False):
    driver = pinned("sdcc2.c", "7ead222e1e11f609f73165af95848913be4b00ff1667beb71ea81c3a3d6c8707")
    anchor = "    sd_report(d->monitor, SD_COMMAND"
    guard = """    if (data) {
        if (idx != 17 || mode != (TM_BLKCNT | TM_READ) ||
            (arg != 0 && arg != 2050 && arg != 6293502 && arg != 29362174))
            return SDCC2_ERR_ARG;
    } else if (mode || !(idx == 0 || idx == 8 || idx == 55 || idx == 41 || idx == 2 ||
                         idx == 3 || idx == 9 || idx == 7 || idx == 13)) {
        return SDCC2_ERR_ARG;
    }
"""
    if root:
        guard = replace_once(guard, "arg != 2050 && arg != 6293502 && arg != 29362174",
                             "(arg < 2048u || arg >= 29362176u)")
    # The ARM32 P1e observer drew the command on the panel before every
    # submission. In XNU there is no observer. Leave explicit idle clocks
    # between non-data commands and flush the interrupt acknowledgement.
    driver = replace_once(driver, anchor, guard + anchor)
    driver = replace_once(driver, "    WR32(d, SD_ARG, arg);", """    (void)RD32(d, SD_INT_STATUS);
    if (!data)
        delay_us(d, 250);
    WR32(d, SD_ARG, arg);""")
    driver = replace_once(driver, "    int ready = 0;", """    int ready = 0;
    unsigned retries = 0;""")
    pair = driver[driver.index("        if (send_cmd(d, 55,"):driver.index("        if (ocr &")]
    driver = replace_once(driver, pair, """        rc = send_cmd(d, 55, 0, RSP_R1, 0, 0, &r);
        if (!rc)
            rc = send_cmd(d, 41, acmd41_arg, RSP_R3, 0, 0, &ocr);
        if (rc) {
            if ((rc != SDCC2_ERR_CMD_TIMEOUT && rc != SDCC2_ERR_INHIBIT) || retries >= 2)
                return fail(d, SDCC2_ERR_ACMD41);
            retries++;
            delay_us(d, 10000);
            d->has_error = false;
            d->err_cmd = 0;
            d->err_int = d->err_ps = d->err_resp = 0;
            continue;
        }
        d->info.ocr = ocr;
""")
    return driver


def install(xnu, root=False):
    driver = source(xnu, "bsd/dev/vince_emmc.c")
    source(xnu, "bsd/dev/vince_emmc_hw.c")
    diag = source(xnu, "osfmk/arm64/vince_diag.c")
    hdr = pinned("sdcc2.h", "2201bbd9ef4f2465db347a595d355c9d01e0284e50ea89ddcbc7d58e2cdf1d2e")
    start = driver.index("#if defined(VINCE)")
    prefix = driver[start:driver.index('#include "vince_emmc_hw.h"')] + '#include "sdcc2.h"\n'
    prefix += driver[driver.index("extern vm_offset_t ml_io_map"):driver.index("#define VE_CORE_PA")]
    body = prefix + board() + (RO / "tiffany_volume.inc").read_text("utf8")
    outputs = {}
    if root:
        name = "iokit/bsddev/IOKitBSDInit.cpp"
        require(digest(xnu / name) == "7438e7f260c2f3d860ee1f5d42eeb06b4f063fba56f1f603a24da5b8168841cc",
                "Unexpected IOFindBSDRoot source")
        init = (xnu / name).read_text("utf8")
        init = replace_once(init, '"emmcroot0"', '"sdroot0"')
        init = replace_once(init, "VINCE eMMC root", "TIFFANY SD root")
        outputs[name] = replace_once(init, "VINCE: root on a GPT partition of the internal eMMC",
                                     "TIFFANY: read-only SDCC2 HFSX root")
        body += (RO / "tiffany_request.inc").read_text("utf8")
        body += (RO / "tiffany_root.inc").read_text("utf8")
        for shared in ("tiffany_ro_request.h", "tiffany_ro_bsd.inc"):
            outputs["bsd/dev/" + shared] = (PROBE / shared).read_text("utf8")
    else:
        body += (RO / "tiffany_sd.inc").read_text("utf8")
    anchor = "vd_irq_line(unsigned int sec)\n{"
    diag = replace_once(diag, anchor, anchor + "\n\textern void tiffany_sd_heartbeat(void);\n"
                        "\ttiffany_sd_heartbeat();")
    outputs.update({"bsd/dev/vince_emmc.c": body, "bsd/dev/vince_emmc_hw.c": transport(root),
                    "bsd/dev/sdcc2.h": hdr, "osfmk/arm64/vince_diag.c": diag})
    for name, text in outputs.items():
        path = xnu / name
        path.write_bytes(text.encode())
        print("Tiffany SD", name, digest(path))
    git(xnu, "add", "-f", "--", *outputs)
    print("Tiffany SD tree", git(xnu, "write-tree").decode().strip(), flush=True)
