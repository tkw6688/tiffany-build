#include "board.h"
#include "sdcc2.h"

/* ---- read-only SDCC2 (microSD/TF) bring-up and sector checks ----
 * MMIO is reached identity-mapped with the MMU and D-cache off (entry.S).
 * Touched: SDCC2 core/SDHCI, its GCC clocks, a read-only GPIO133 sample, and
 * (via the driver's P1e pad hooks) only the CMD/DATA bias fields of the SDC2
 * pad register, restored afterwards.  No SDCC1/eMMC, SPMI/PMIC or card write
 * command; no other TLMM configuration. */
static inline void sd_barrier(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline uint32_t sd_reg32(uint32_t a) {
    return *(volatile const uint32_t *)(uintptr_t)a;
}
static inline void sd_reg_w32(uint32_t a, uint32_t v) {
    *(volatile uint32_t *)(uintptr_t)a = v;
    sd_barrier();
}

static uint32_t sd_hc_rd32(void *ctx, uint32_t off) {
    (void)ctx;
    return *(volatile const uint32_t *)(uintptr_t)(SDCC2_HC_PA + off);
}
static uint16_t sd_hc_rd16(void *ctx, uint32_t off) {
    (void)ctx;
    return *(volatile const uint16_t *)(uintptr_t)(SDCC2_HC_PA + off);
}
static uint8_t sd_hc_rd8(void *ctx, uint32_t off) {
    (void)ctx;
    return *(volatile const uint8_t *)(uintptr_t)(SDCC2_HC_PA + off);
}
static void sd_hc_wr32(void *ctx, uint32_t off, uint32_t v) {
    (void)ctx;
    *(volatile uint32_t *)(uintptr_t)(SDCC2_HC_PA + off) = v;
    sd_barrier();
}
static void sd_hc_wr16(void *ctx, uint32_t off, uint16_t v) {
    (void)ctx;
    *(volatile uint16_t *)(uintptr_t)(SDCC2_HC_PA + off) = v;
    sd_barrier();
}
static void sd_hc_wr8(void *ctx, uint32_t off, uint8_t v) {
    (void)ctx;
    *(volatile uint8_t *)(uintptr_t)(SDCC2_HC_PA + off) = v;
    sd_barrier();
}
static uint32_t sd_core_rd32(void *ctx, uint32_t off) {
    (void)ctx;
    return *(volatile const uint32_t *)(uintptr_t)(SDCC2_CORE_PA + off);
}
static void sd_core_wr32(void *ctx, uint32_t off, uint32_t v) {
    (void)ctx;
    *(volatile uint32_t *)(uintptr_t)(SDCC2_CORE_PA + off) = v;
    sd_barrier();
}

/* CNTVCT at 19.2 MHz. Multiply by round(2^32 * 5/96) in two parts
 * so we retain the high word on ARM32 without a division runtime. */
static uint64_t sd_us(void *ctx) {
    (void)ctx;
    uint64_t t = ticks();
    const uint32_t scale = 223696213u;
    return (t >> 32) * scale + (((uint64_t)(uint32_t)t * scale) >> 32);
}

void sdcc2_delay(uint32_t us) {
    uint64_t start = sd_us(0);
    while (sd_us(0) - start < us) { }
}

static int sd_branch_on(SdMonitor *m, const char *name, uint32_t cbcr) {
    sd_report(m, SD_STAGE, name, cbcr);
    sd_reg_w32(cbcr, sd_reg32(cbcr) | 1u);
    uint64_t start = sd_us(0);
    uint32_t v;
    do {
        v = sd_reg32(cbcr);
    } while ((v & (1u << 31)) && sd_us(0) - start < 10000u);
    sd_report(m, SD_SAMPLE, name, v);
    return (v & (1u << 31)) ? -1 : 0;
}

static int sd_set_clock(void *ctx, uint32_t hz) {
    SdMonitor *m = ctx;
    sd_report(m, SD_STAGE, "GCC RCG", hz);
    /* Keep unrelated bits inherited from LK. XO / 12 * 1/4 or XO / 1. */
    uint32_t cfg = sd_reg32(SDCC2_GCC_CFG) & ~0x371fu;
    if (hz == 400000u) {
        sd_reg_w32(SDCC2_GCC_M, 1u);
        sd_reg_w32(SDCC2_GCC_N, 0xfcu);
        sd_reg_w32(SDCC2_GCC_D, 0xfbu);
        cfg |= 23u | (2u << 12);
    } else if (hz == SDCC2_XFER_HZ) {
        cfg |= 1u;
    } else {
        return -1;
    }
    sd_reg_w32(SDCC2_GCC_CFG, cfg);
    sd_reg_w32(SDCC2_GCC_RCG, sd_reg32(SDCC2_GCC_RCG) | 1u);
    uint64_t start = sd_us(0);
    uint32_t rcg;
    do {
        rcg = sd_reg32(SDCC2_GCC_RCG);
    } while ((rcg & 1u) && sd_us(0) - start < 5000u);
    sd_report(m, SD_SAMPLE, "RCG", rcg);
    if (rcg & 1u) return -1;
    return sd_branch_on(m, "APPS", SDCC2_GCC_APPS_CBCR);
}

static int sd_clocks_init(void *ctx) {
    sd_report(ctx, SD_STAGE, "GCC BCR", SDCC2_GCC_BCR);
    uint32_t bcr = sd_reg32(SDCC2_GCC_BCR);
    sd_reg_w32(SDCC2_GCC_BCR, bcr | 1u);
    sdcc2_delay(300u);
    sd_reg_w32(SDCC2_GCC_BCR, bcr & ~1u);
    sdcc2_delay(300u);
    /* Bring up BOTH branches before the first HC/core access, including
     * RESET_ALL. No assumptions about which clocks LK left running. */
    if (sd_branch_on(ctx, "AHB", SDCC2_GCC_AHB_CBCR)) return -1;
    return sd_set_clock(ctx, 400000u);
}

/* Read-only sample of GPIO133 (bring-up uses HOST_CTL CDTEST). */
uint32_t sdcc2_cd_raw(void) {
    return sd_reg32(SDCC2_TLMM_GPIO_IN) & 1u;
}

/* SDC2 card-slot pad bias register (0x01109000); the driver decides when and
 * which bits to write (only CMD/DATA bias fields, restored afterwards). */
static uint32_t sd_pad_read(void *ctx) {
    (void)ctx;
    return sd_reg32(SDCC2_PAD_PA);
}
static void sd_pad_write(void *ctx, uint32_t v) {
    (void)ctx;
    sd_reg_w32(SDCC2_PAD_PA, v);
}

/* Filled on the stack at run time: the probe is linked at 0 but LK loads it
 * at 0x10008000, so a static table of link-time function addresses would not
 * be relocated (PIE code takes function addresses PC-relative). */
void sdcc2_board_init(Sdcc2 *d, struct sdcc2_ops *o, SdMonitor *m, uint8_t *buf) {
    o->rd32 = sd_hc_rd32; o->rd16 = sd_hc_rd16; o->rd8 = sd_hc_rd8;
    o->wr32 = sd_hc_wr32; o->wr16 = sd_hc_wr16; o->wr8 = sd_hc_wr8;
    o->crd32 = sd_core_rd32; o->cwr32 = sd_core_wr32;
    o->us = sd_us; o->delay_us = 0;
    o->set_clock = sd_set_clock; o->card_present = 0;
    o->clocks_init = sd_clocks_init;
    o->pad_read = sd_pad_read; o->pad_write = sd_pad_write;
    sdcc2_init(d, o, m, buf);
    d->monitor = m;
}
