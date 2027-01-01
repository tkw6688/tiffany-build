/*
 * Read-only SDCC2 (external microSD) probe, linked into the ARM32 probe image
 * and host-tested separately.  See sdcc2.h for the scope and hardware
 * constants.  No libc: no memcpy/memset; no 64-bit division.
 */
#include "sdcc2.h"

/* SDHCI registers (offsets from the SDHCI block base 0x07864900). */
#define SD_BLKSIZE      0x04u
#define SD_BLKCOUNT     0x06u
#define SD_ARG          0x08u
#define SD_XFER_MODE    0x0cu
#define SD_CMD          0x0eu
#define SD_RESP0        0x10u
#define SD_BUF          0x20u
#define SD_PRESENT      0x24u
#define SD_HOST_CTL     0x28u
#define SD_POWER        0x29u
#define SD_CLK_CTL      0x2cu
#define SD_TIMEOUT      0x2eu
#define SD_SW_RESET     0x2fu
#define SD_INT_STATUS   0x30u
#define SD_INT_ENABLE   0x34u
#define SD_SIG_ENABLE   0x38u
#define SD_HOST_CTL2    0x3eu
#define SD_VENDOR_SPEC  0x10cu

/* Qualcomm SDCC core registers (offsets from 0x07864000). */
#define CORE_HC_MODE        0x78u
#define CORE_PWRCTL_STATUS  0xdcu
#define CORE_PWRCTL_MASK    0xe0u
#define CORE_PWRCTL_CLEAR   0xe4u
#define CORE_PWRCTL_CTL     0xe8u

/* Vendor-spec power-on value + pad power-switch enable (Surnia SD slot). */
#define VENDOR_SPEC_POR     0x0000a9cu
#define VS_IO_PAD_SWITCH_EN (1u << 15)

#define INT_CC          (1u << 0)
#define INT_TC          (1u << 1)
#define INT_BWR         (1u << 4)
#define INT_BRR         (1u << 5)
/* Same masks as the MSM8953 eMMC probe (0965-vince-emmc-root.patch). */
#define INT_ERRORS      0x07ff8000u
#define INT_ENABLE_MASK 0x07ff8033u

#define PS_CMD_INHIBIT  (1u << 0)
#define PS_DAT_INHIBIT  (1u << 1)
#define PS_DAT_ACTIVE   (1u << 2)

/* HOST_CTL: 1-bit, PIO, normal speed, CDTEST=1/CDTL=1 forces card present. */
#define HOST_CTL_CDTEST 0xc0u

#define CLK_INT_EN      0x0001u
#define CLK_INT_STABLE  0x0002u
#define CLK_CARD_EN     0x0004u

#define RESET_ALL       0x01u
#define RESET_CMD_DATA  0x06u

/* Command register response/data bits (Linux/Surnia naming). */
#define CMD_RESP_NONE   0x00u
#define CMD_RESP_136    0x01u
#define CMD_RESP_48     0x02u
#define CMD_RESP_48_BSY 0x03u
#define CMD_CRC         0x08u
#define CMD_INDEX       0x10u
#define CMD_DATA        0x20u

#define TM_BLKCNT       0x02u
#define TM_READ         0x10u
#define TM_MULTI        0x20u
#define TM_AUTOCMD12    0x04u

#define R1_READY_FOR_DATA (1u << 8)
#define R1_STATE(s)       (((s) >> 9) & 0xfu)
#define R1_STATE_TRAN     4u
#define R1_ERRORS         0xfdf90008u  /* SD card status, not the host IRQ bits */

#define RSP_NONE 0u
#define RSP_R1   1u
#define RSP_R1B  2u
#define RSP_R2   3u
#define RSP_R3   4u

#define RD32(d,o)   ((d)->ops->rd32((d)->ctx, (o)))
#define RD16(d,o)   ((d)->ops->rd16((d)->ctx, (o)))
#define RD8(d,o)    ((d)->ops->rd8((d)->ctx, (o)))
#define WR32(d,o,v) ((d)->ops->wr32((d)->ctx, (o), (v)))
#define WR16(d,o,v) ((d)->ops->wr16((d)->ctx, (o), (v)))
#define WR8(d,o,v)  ((d)->ops->wr8((d)->ctx, (o), (v)))

static uint64_t now_us(Sdcc2 *d) {
    return d->ops->us ? d->ops->us(d->ctx) : 0;
}

static void delay_us(Sdcc2 *d, uint32_t us) {
    if (d->ops->delay_us) {
        d->ops->delay_us(d->ctx, us);
    } else if (d->ops->us) {
        uint64_t end = d->ops->us(d->ctx) + us;
        while (d->ops->us(d->ctx) < end)
            ;
    }
}

static void step(Sdcc2 *d, char ch) {
    if (d->nsteps + 1 < SDCC2_STEPS_N) {
        d->steps[d->nsteps++] = ch;
        d->steps[d->nsteps] = 0;
    }
}

static void stage(Sdcc2 *d, const char *label, uint32_t value) {
    sd_report(d->monitor, SD_STAGE, label, value);
}

static int fail(Sdcc2 *d, int err) {
    step(d, '!');
    if (!d->err) d->err = err;
    return err;
}

/* Card-slot pad bias (P1e).  Only the two bias fields are ever written;
 * every other pad bit is preserved, and nothing is written at all unless the
 * original value matches the P1d board state.  kext port note: pad_read /
 * pad_write are the only board-specific part (TLMM readl/writel). */
int sdcc2_pad_apply(Sdcc2 *d) {
    if (!d) return SDCC2_ERR_ARG;
    if (d->pad_begun) return d->pad_apply_res;
    d->pad_begun = true;
    if (!d->ops->pad_read || !d->ops->pad_write) {
        d->pad_used = false;
        d->pad_apply_res = SDCC2_OK;
        return SDCC2_OK;
    }
    d->pad_used = true;
    uint32_t orig = d->ops->pad_read(d->ctx);
    d->pad_orig = orig;
    if (orig != SDCC2_PAD_POR) {
        d->pad_skipped = true;
        d->pad_apply_res = SDCC2_ERR_PAD_SKIP;
        return SDCC2_ERR_PAD_SKIP;
    }
    uint32_t want = (orig & ~SDCC2_PAD_PULL_MASK) | (SDCC2_PAD_PULL_UP & SDCC2_PAD_PULL_MASK);
    d->ops->pad_write(d->ctx, want);
    d->pad_on = d->ops->pad_read(d->ctx);
    d->pad_applied = d->pad_on == want;
    d->pad_apply_res = d->pad_applied ? SDCC2_OK : SDCC2_ERR_PAD_WRITE;
    return d->pad_apply_res;
}

int sdcc2_pad_restore(Sdcc2 *d) {
    if (!d) return SDCC2_ERR_ARG;
    if (d->pad_end_done) return d->pad_end_res;
    if (!d->pad_begun || d->pad_skipped || !d->pad_used) {
        d->pad_end_res = SDCC2_OK;
        return SDCC2_OK;
    }
    d->pad_end_done = true;
    uint32_t cur = d->ops->pad_read(d->ctx);
    uint32_t want = (cur & ~SDCC2_PAD_PULL_MASK) | (d->pad_orig & SDCC2_PAD_PULL_MASK);
    d->ops->pad_write(d->ctx, want);
    d->pad_back = d->ops->pad_read(d->ctx);
    d->pad_restored = d->pad_back == d->pad_orig;
    d->pad_end_res = d->pad_restored ? SDCC2_OK : SDCC2_ERR_PAD_RESTORE;
    return d->pad_end_res;
}

static void trace_add(Sdcc2 *d, uint8_t cmd, int res, uint32_t intst, uint32_t resp) {
    unsigned i = d->ntrace < SDCC2_TRACE_N ? d->ntrace++ : SDCC2_TRACE_N - 1;
    d->trace_cmd[i] = cmd;
    d->trace_res[i] = (int16_t)res;
    d->trace_int[i] = intst;
    d->trace_resp[i] = resp;
    /* Do not draw while a PIO read is in flight. */
    if (cmd != 17 || res)
        sd_report(d->monitor, SD_RESPONSE, "RESP", resp);
}

static void note_err(Sdcc2 *d, uint8_t cmd, uint32_t intst, uint32_t ps, uint32_t resp) {
    if (!d->has_error) {
        d->has_error = true;
        d->err_cmd = cmd;
        d->err_int = intst;
        d->err_ps = ps;
        d->err_resp = resp;
    }
}

static int reset_lines(Sdcc2 *d, uint8_t mask) {
    WR8(d, SD_SW_RESET, mask);
    uint64_t end = now_us(d) + 100000;
    while (RD8(d, SD_SW_RESET) & mask) {
        if (now_us(d) > end) return SDCC2_ERR_RESET;
    }
    return SDCC2_OK;
}

/* Preserve the last status even if the requested bit never appears. */
static uint32_t wait_int(Sdcc2 *d, uint32_t want, uint32_t timeout_us) {
    uint64_t end = now_us(d) + timeout_us;
    for (;;) {
        uint32_t st = RD32(d, SD_INT_STATUS);
        if (st & INT_ERRORS) return st;
        if (st & want) return st;
        if (now_us(d) > end) return st;
    }
}

static uint16_t cmd_flags(unsigned rtype, int data) {
    uint16_t f;
    switch (rtype) {
    case RSP_R1:  f = CMD_RESP_48 | CMD_CRC | CMD_INDEX; break;
    case RSP_R1B: f = CMD_RESP_48_BSY | CMD_CRC | CMD_INDEX; break;
    case RSP_R2:  f = CMD_RESP_136 | CMD_CRC; break;
    case RSP_R3:  f = CMD_RESP_48; break;
    default:      f = CMD_RESP_NONE; break;
    }
    if (data) f |= CMD_DATA;
    return f;
}

static int send_cmd(Sdcc2 *d, uint8_t idx, uint32_t arg, unsigned rtype,
                    uint16_t mode, int data, uint32_t *resp) {
    sd_report(d->monitor, SD_COMMAND, "CMD", idx);
    uint32_t inhibit = PS_CMD_INHIBIT | ((data || rtype == RSP_R1B) ? PS_DAT_INHIBIT : 0);
    uint64_t end = now_us(d) + 200000;
    uint32_t ps = 0;
    for (;;) {
        ps = RD32(d, SD_PRESENT);
        if (!(ps & inhibit)) break;
        if (now_us(d) > end) {
            note_err(d, idx, 0, ps, 0);
            trace_add(d, idx, SDCC2_ERR_INHIBIT, 0, 0);
            reset_lines(d, RESET_CMD_DATA);
            return SDCC2_ERR_INHIBIT;
        }
    }
    WR32(d, SD_INT_STATUS, 0xffffffffu);
    WR32(d, SD_ARG, arg);
    WR16(d, SD_XFER_MODE, mode);
    WR16(d, SD_CMD, (uint16_t)(((uint16_t)idx << 8) | cmd_flags(rtype, data)));

    end = now_us(d) + 250000;
    uint32_t st = 0;
    for (;;) {
        st = RD32(d, SD_INT_STATUS);
        if (st & INT_ERRORS) {
            note_err(d, idx, st, RD32(d, SD_PRESENT), 0);
            trace_add(d, idx, SDCC2_ERR_CMD_ERROR, st, 0);
            WR32(d, SD_INT_STATUS, 0xffffffffu);
            reset_lines(d, RESET_CMD_DATA);
            return SDCC2_ERR_CMD_ERROR;
        }
        if (st & INT_CC) break;
        if (now_us(d) > end) {
            note_err(d, idx, st, RD32(d, SD_PRESENT), 0);
            trace_add(d, idx, SDCC2_ERR_CMD_TIMEOUT, st, 0);
            reset_lines(d, RESET_CMD_DATA);
            return SDCC2_ERR_CMD_TIMEOUT;
        }
    }
    uint32_t r = rtype == RSP_NONE ? 0 : RD32(d, SD_RESP0);
    if (resp) *resp = r;
    WR32(d, SD_INT_STATUS, INT_CC);

    if (rtype == RSP_R1B && !data) {
        stage(d, "CMD7 BUSY", r);
        end = now_us(d) + 1000000;
        for (;;) {
            st = RD32(d, SD_INT_STATUS);
            if (st & INT_ERRORS) {
                note_err(d, idx, st, RD32(d, SD_PRESENT), r);
                trace_add(d, idx, SDCC2_ERR_CMD_ERROR, st, r);
                WR32(d, SD_INT_STATUS, 0xffffffffu);
                reset_lines(d, RESET_CMD_DATA);
                return SDCC2_ERR_CMD_ERROR;
            }
            if (st & INT_TC) break;
            if (now_us(d) > end) {
                note_err(d, idx, st, RD32(d, SD_PRESENT), r);
                trace_add(d, idx, SDCC2_ERR_CMD_TIMEOUT, st, r);
                reset_lines(d, RESET_CMD_DATA);
                return SDCC2_ERR_CMD_TIMEOUT;
            }
        }
        WR32(d, SD_INT_STATUS, INT_TC);
    }
    trace_add(d, idx, SDCC2_OK, st, r);
    return SDCC2_OK;
}

/* SDHCI 136-bit response registers -> 128-bit CID/CSD words (bits 127..96 first). */
static void read_r2(Sdcc2 *d, uint32_t out[4]) {
    uint32_t r[4];
    for (unsigned i = 0; i < 4; i++)
        r[i] = RD32(d, SD_RESP0 + 4u * i);
    for (unsigned i = 0; i < 4; i++) {
        out[i] = r[3 - i] << 8;
        if (i != 3) out[i] |= r[2 - i] >> 24;
    }
}

static int pwr_handshake(Sdcc2 *d, const char *name, uint32_t window_us) {
    if (!d->ops->crd32) return SDCC2_OK;
    stage(d, name, CORE_PWRCTL_STATUS);
    /* Wait for the first event, then for 3 ms of quiet. A reasserting
     * request must never extend the absolute deadline indefinitely. */
    uint64_t start = now_us(d), last = start;
    uint32_t seen = 0;
    for (;;) {
        uint32_t st = d->ops->crd32(d->ctx, CORE_PWRCTL_STATUS) & 0xfu;
        uint64_t now = now_us(d);
        if (st) {
            uint32_t ack = ((st & 3u) ? 1u : 0u) | ((st & 0xcu) ? 4u : 0u);
            d->ops->cwr32(d->ctx, CORE_PWRCTL_CLEAR, st);
            d->ops->cwr32(d->ctx, CORE_PWRCTL_CTL, ack);
            seen |= st;
            last = now;
        }
        if (!st && now - last >= (seen ? 3000u : window_us)) break;
        if (now - start >= window_us + 10000u) {
            sd_report(d->monitor, SD_SAMPLE, "PWR STUCK", seen);
            return SDCC2_ERR_POWER;
        }
        delay_us(d, 100);
    }
    sd_report(d->monitor, SD_SAMPLE, name, seen);
    return SDCC2_OK;
}

static int set_clock(Sdcc2 *d, uint32_t hz) {
    stage(d, "CLOCK OFF", hz);
    WR16(d, SD_CLK_CTL, 0);
    int r = d->ops->set_clock ? d->ops->set_clock(d->ctx, hz) : SDCC2_ERR_CLOCK;
    if (r) return SDCC2_ERR_CLOCK;
    stage(d, "HC CLOCK", hz);
    WR16(d, SD_CLK_CTL, CLK_INT_EN);                 /* divider 0: GCC rate as is */
    uint64_t end = now_us(d) + 50000;
    uint16_t ctl;
    do {
        ctl = RD16(d, SD_CLK_CTL);
    } while (!(ctl & CLK_INT_STABLE) && now_us(d) < end);
    sd_report(d->monitor, SD_SAMPLE, "HC CLK", ctl);
    if (!(ctl & CLK_INT_STABLE)) return SDCC2_ERR_CLOCK;
    WR16(d, SD_CLK_CTL, CLK_INT_EN | CLK_CARD_EN);
    delay_us(d, 3000);
    return SDCC2_OK;
}

void sdcc2_init(Sdcc2 *d, const struct sdcc2_ops *ops, void *ctx, uint8_t *buf512) {
    d->ops = ops;
    d->ctx = ctx;
    d->monitor = 0;
    d->buf = buf512;
    d->info.rca = d->info.ocr = 0;
    for (unsigned i = 0; i < 4; i++) d->info.cid[i] = d->info.csd[i] = 0;
    d->info.sectors = 0;
    d->info.csd_structure = 0;
    d->info.sd_v2 = d->info.high_capacity = 0;
    d->info.present = 0;
    d->identified = false;
    d->has_error = false;
    d->err = 0;
    d->err_cmd = 0;
    d->err_int = d->err_ps = d->err_resp = 0;
    d->ntrace = 0;
    d->nsteps = 0;
    d->steps[0] = 0;
    d->pad_used = d->pad_begun = d->pad_skipped = false;
    d->pad_applied = d->pad_end_done = d->pad_restored = false;
    d->pad_orig = d->pad_on = d->pad_back = 0;
    d->pad_apply_res = d->pad_end_res = SDCC2_OK;
}

static int controller_init(Sdcc2 *d) {
    const struct sdcc2_ops *o = d->ops;
    if (o->card_present) {
        int p = o->card_present(d->ctx);
        if (p == 0) return fail(d, SDCC2_ERR_NOCARD);
        d->info.present = p > 0 ? 1 : 2;
    } else {
        d->info.present = 2;
    }

    /* P1e: CMD/DATA pull-up in the card-slot pad before any controller use. */
    int pr = sdcc2_pad_apply(d);
    if (pr) return fail(d, pr);

    /* Reset and enable the interface and core clocks before HC access. */
    if (o->clocks_init && o->clocks_init(d->ctx)) return fail(d, SDCC2_ERR_CLOCK);
    step(d, 'G');

    /* Vendor-spec power-on value, Qualcomm HC mode, power-control mask. */
    stage(d, "VENDOR", SD_VENDOR_SPEC);
    WR32(d, SD_VENDOR_SPEC, VENDOR_SPEC_POR | VS_IO_PAD_SWITCH_EN);
    if (o->crd32 && o->cwr32) {
        stage(d, "HC MODE", CORE_HC_MODE);
        o->cwr32(d->ctx, CORE_HC_MODE, 1);
        o->cwr32(d->ctx, CORE_HC_MODE, o->crd32(d->ctx, CORE_HC_MODE) | (1u << 13));
        o->cwr32(d->ctx, CORE_PWRCTL_MASK, 0xfu);
    }
    step(d, 'H');
    if (pwr_handshake(d, "PWR PRE", 2000)) return fail(d, SDCC2_ERR_POWER);

    /* Reset the whole SDHCI block (controller reset). */
    stage(d, "RESET ALL", SD_SW_RESET);
    if (reset_lines(d, RESET_ALL)) return fail(d, SDCC2_ERR_RESET);
    step(d, 'R');
    if (pwr_handshake(d, "PWR RESET", 10000)) return fail(d, SDCC2_ERR_POWER);

    /* The reset can clear VENDOR_SPEC; restore it (vince_emmc_hw.c order). */
    stage(d, "HC SETUP", SD_INT_ENABLE);
    WR32(d, SD_VENDOR_SPEC, VENDOR_SPEC_POR | VS_IO_PAD_SWITCH_EN);
    WR8(d, SD_TIMEOUT, 0x0eu);
    WR32(d, SD_INT_STATUS, 0xffffffffu);
    WR32(d, SD_INT_ENABLE, INT_ENABLE_MASK);
    WR32(d, SD_SIG_ENABLE, 0);
    WR8(d, SD_HOST_CTL, HOST_CTL_CDTEST);   /* HOST_CTL CDTEST forces card present */
    WR16(d, SD_HOST_CTL2, 0);
    /* 3.0 V bus power on (Surnia SD reference; PMIC rails assumed left on by LK). */
    stage(d, "BUS ON", 0x0du);
    WR8(d, SD_POWER, 0x0du);
    if (pwr_handshake(d, "PWR BUS", 30000)) return fail(d, SDCC2_ERR_POWER);
    step(d, 'P');

    if (set_clock(d, 400000u)) return fail(d, SDCC2_ERR_CLOCK);
    step(d, 'C');
    return SDCC2_OK;
}

static int card_init(Sdcc2 *d) {
    uint32_t r = 0, ocr = 0;

    int rc = send_cmd(d, 0, 0, RSP_NONE, 0, 0, 0);
    if (rc) return fail(d, rc);
    step(d, '0');
    delay_us(d, 2000);              /* SD init: >= 1 ms after CMD0 (Surnia sleeps 2 ms) */

    /* CMD8: interface condition.  An old card may reject it; continue without HCS. */
    d->info.sd_v2 = 0;
    rc = send_cmd(d, 8, 0x1aau, RSP_R1, 0, 0, &r);
    if (!rc) {
        if ((r & 0xfffu) != 0x1aau) {
            note_err(d, 8, 0, RD32(d, SD_PRESENT), r);
            return fail(d, SDCC2_ERR_CMD8);
        }
        d->info.sd_v2 = 1;
        step(d, '8');
    } else {
        /* Only a missing response is compatible with a legacy SDSC.
         * The CMD8 trace remains visible even if CMD55 fails next. */
        if (rc != SDCC2_ERR_CMD_TIMEOUT &&
            !(rc == SDCC2_ERR_CMD_ERROR && (d->err_int & 0x07ff0000u) == 0x10000u))
            return fail(d, rc);
        d->has_error = false;
        d->err = 0;
        d->err_cmd = 0;
        d->err_int = d->err_ps = d->err_resp = 0;
        step(d, 'o');
    }

    uint32_t acmd41_arg = (d->info.sd_v2 ? (1u << 30) : 0u) | 0x00ff8000u;
    int ready = 0;
    uint64_t begin = now_us(d);
    for (int i = 0; i < 100 && now_us(d) - begin < 2000000u; i++) {
        if (send_cmd(d, 55, 0, RSP_R1, 0, 0, &r)) return fail(d, SDCC2_ERR_ACMD41);
        if (send_cmd(d, 41, acmd41_arg, RSP_R3, 0, 0, &ocr)) return fail(d, SDCC2_ERR_ACMD41);
        if (ocr & (1u << 31)) { ready = 1; break; }
        delay_us(d, 10000);
    }
    if (!ready) return fail(d, SDCC2_ERR_ACMD41);
    d->info.ocr = ocr;
    d->info.high_capacity = (uint8_t)((ocr >> 30) & 1u);
    step(d, 'A');

    if ((rc = send_cmd(d, 2, 0, RSP_R2, 0, 0, 0))) return fail(d, rc);
    read_r2(d, d->info.cid);
    step(d, '2');

    if ((rc = send_cmd(d, 3, 0, RSP_R1, 0, 0, &r))) return fail(d, rc);
    d->info.rca = r >> 16;
    if (!d->info.rca) return fail(d, SDCC2_ERR_RCA);
    step(d, '3');

    if ((rc = send_cmd(d, 9, d->info.rca << 16, RSP_R2, 0, 0, 0))) return fail(d, rc);
    read_r2(d, d->info.csd);
    d->info.sectors = sdcc2_csd_sectors(d->info.csd, &d->info.csd_structure);
    step(d, '9');

    if ((rc = send_cmd(d, 7, d->info.rca << 16, RSP_R1B, 0, 0, &r))) return fail(d, rc);
    step(d, '7');

    if (set_clock(d, SDCC2_XFER_HZ)) return fail(d, SDCC2_ERR_CLOCK);
    step(d, 'c');

    if ((rc = send_cmd(d, 13, d->info.rca << 16, RSP_R1, 0, 0, &r))) return fail(d, rc);
    if ((r & R1_ERRORS) || !(r & R1_READY_FOR_DATA) || R1_STATE(r) != R1_STATE_TRAN) {
        note_err(d, 13, 0, RD32(d, SD_PRESENT), r);
        return fail(d, SDCC2_ERR_STATE);
    }
    step(d, 'S');
    return SDCC2_OK;
}

int sdcc2_identify(Sdcc2 *d) {
    if (!d || !d->ops || !d->buf) return SDCC2_ERR_ARG;
    const struct sdcc2_ops *o = d->ops;
    if (!o->rd32 || !o->rd16 || !o->rd8 || !o->wr32 || !o->wr16 || !o->wr8 || !o->us ||
        (o->crd32 && !o->cwr32))
        return fail(d, SDCC2_ERR_NO_OPS);
    int r = controller_init(d);
    if (r) {
        if (d->pad_begun && !d->pad_skipped) sdcc2_pad_restore(d);
        return r;
    }
    r = card_init(d);
    if (r) {
        if (d->pad_begun && !d->pad_skipped) sdcc2_pad_restore(d);
        return r;
    }
    d->identified = true;
    return SDCC2_OK;
}

static int data_error(Sdcc2 *d, const char *where, uint32_t st, uint32_t resp) {
    note_err(d, 17, st, RD32(d, SD_PRESENT), resp);
    stage(d, where, st);
    trace_add(d, 17, SDCC2_ERR_DATA, st, resp);
    WR32(d, SD_INT_STATUS, 0xffffffffu);
    reset_lines(d, RESET_CMD_DATA);
    return SDCC2_ERR_DATA;
}

int sdcc2_read_block(Sdcc2 *d, uint32_t lba) {
    if (!d || !d->ops || !d->buf) return SDCC2_ERR_ARG;
    if (!d->identified) return SDCC2_ERR_STATE;
    if (!d->info.high_capacity && lba > 0x7fffffu) return SDCC2_ERR_ARG;
    uint32_t arg = d->info.high_capacity ? lba : (lba << 9);

    /* Wait for the data lines to be free too. */
    stage(d, "READ LBA", lba);
    uint64_t end = now_us(d) + 200000;
    uint32_t ps, resp;
    while ((ps = RD32(d, SD_PRESENT)) & (PS_CMD_INHIBIT | PS_DAT_INHIBIT)) {
        if (now_us(d) > end) {
            note_err(d, 17, 0, ps, 0);
            return SDCC2_ERR_INHIBIT;
        }
    }
    WR16(d, SD_BLKSIZE, SDCC2_BLK);
    WR16(d, SD_BLKCOUNT, 1);
    if (send_cmd(d, 17, arg, RSP_R1, TM_BLKCNT | TM_READ, 1, &resp))
        return SDCC2_ERR_DATA;
    if (resp & R1_ERRORS)
        return data_error(d, "CMD17 R1", RD32(d, SD_INT_STATUS), resp);

    /* PIO: one Buffer-Read-Ready, 512 bytes from the data port, then TC. */
    uint32_t st = wait_int(d, INT_BRR, 500000);
    if (!(st & INT_BRR) || (st & INT_ERRORS)) return data_error(d, "CMD17 BRR", st, resp);
    WR32(d, SD_INT_STATUS, INT_BRR);
    for (unsigned i = 0; i < SDCC2_BLK / 4u; i++) {
        uint32_t w = RD32(d, SD_BUF);
        d->buf[4u*i + 0] = (uint8_t)w;
        d->buf[4u*i + 1] = (uint8_t)(w >> 8);
        d->buf[4u*i + 2] = (uint8_t)(w >> 16);
        d->buf[4u*i + 3] = (uint8_t)(w >> 24);
    }
    st = wait_int(d, INT_TC, 500000);
    if (!(st & INT_TC) || (st & INT_ERRORS)) return data_error(d, "CMD17 TC", st, resp);
    WR32(d, SD_INT_STATUS, INT_TC);
    sd_report(d->monitor, SD_RESPONSE, "RESP", resp);
    return SDCC2_OK;
}

uint32_t sdcc2_bits(const uint32_t r[4], unsigned start, unsigned size) {
    /* r[0] holds bits 127..96 (same layout as Linux UNSTUFF_BITS). */
    unsigned off = 3u - start / 32u, shift = start & 31u;
    uint32_t mask = size < 32u ? (1u << size) - 1u : 0xffffffffu;
    uint32_t v = r[off] >> shift;
    if (size + shift > 32u) v |= r[off - 1u] << ((32u - shift) & 31u);
    return v & mask;
}

uint32_t sdcc2_csd_sectors(const uint32_t csd[4], uint8_t *structure) {
    unsigned st = sdcc2_bits(csd, 126, 2);
    if (structure) *structure = (uint8_t)st;
    if (st == 1) {
        /* CSD v2 (SDHC/SDXC): (C_SIZE + 1) * 1024 sectors; clamp at 2 TiB. */
        uint32_t c = sdcc2_bits(csd, 48, 22) + 1u;
        return c >= 0x400000u ? 0xffffffffu : (c << 10);
    }
    if (st != 0) return 0;
    /* CSD v1 (SDSC): (C_SIZE + 1) * 2^(C_SIZE_MULT + 2) blocks of 2^READ_BL_LEN.
     * Max is 4096 << 11 sectors, which fits in 32 bits without 64-bit shifts. */
    uint32_t c = sdcc2_bits(csd, 62, 12) + 1u;
    uint32_t mult = sdcc2_bits(csd, 47, 3);
    uint32_t bl_len = sdcc2_bits(csd, 80, 4);
    if (bl_len < 9 || bl_len > 11) return 0;
    return c << (mult + 2u + (bl_len - 9u));
}

uint32_t sdcc2_crc32(const uint8_t *p, unsigned n) {
    uint32_t c = 0xffffffffu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++)
            c = (c & 1u) ? (0xedb88320u ^ (c >> 1)) : (c >> 1);
    }
    return ~c;
}
