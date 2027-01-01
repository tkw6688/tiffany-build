/*
 * Read-only SDCC2 (microSD/TF) probe for tiffany (Mi 5X, MSM8953).
 *
 * Linked into the ARM32 probe image only (see probe/main.c and
 * tools/build_probe.py); the ARM64 image does not use it.  All card-side
 * commands issued here are read-only/identification:
 *   CMD0, CMD8, CMD55+ACMD41, CMD2, CMD3, CMD9, CMD7, CMD13, CMD17.
 * No CMD6/ACMD6, CMD16, CMD18, CMD24/25, erase, lock or write command; the
 * bus stays at 1-bit width and single-block PIO reads are used.  The module
 * never touches SDCC1/eMMC or the PMIC/RPM (SPMI).
 *
 * Card-slot pin bias: P1e proved on the Mi 5X that the freshly booted TLMM
 * SDC2 pad is in the reset state (CMD/DATA pull-down, 0x00000BDB), which
 * makes CMD8 fail with 0x000C8000; switching only the CMD (bits 12:11) and
 * DATA[3:0] (bits 10:9) bias fields to pull-up (0x00001FDB) makes
 * identification and CMD17 reads succeed.  sdcc2_identify() therefore asks
 * the board (pad_read/pad_write hooks) for the same temporary pull-up:
 *   - original value != 0x00000BDB: no write at all, SDCC2_ERR_PAD_SKIP;
 *   - write readback mismatch: no card commands, SDCC2_ERR_PAD_WRITE;
 *   - on any identify failure or via sdcc2_pad_restore() the original bias
 *     bits are written back (other pad bits preserved) and read back.
 * Boards without the hooks (NULL) skip this step.
 *
 * Hardware constants (tiffany / MSM8953; evidence in out/P1/SDCC2_HW.md):
 *   SDHCI block  0x07864900  (/soc/sdhci@7864900 "hc_mem", 0x500 bytes)
 *   SDCC core    0x07864000  (/soc/sdhci@7864900 "core_mem", 0x800 bytes;
 *                             the SDHCI block is core + 0x900)
 *   GCC base     0x01800000  (/soc/qcom,gcc@1800000)
 *   GCC SDCC2:   BCR        0x01843000
 *                apps RCG   0x01843004 (CFG +4, M +8, N +0xc, D +0x10)
 *                apps CBCR  0x01843018
 *                AHB CBCR   0x0184301c
 *                (gcc-msm8953: sdcc2_apps_clk_src 0x43004; branches 0x43018/1c)
 *   card detect  GPIO 133 (TLMM 0x01000000 + 0x1000*133; CFG 0x01085000,
 *                IN_OUT 0x01085004).  Not needed for bring-up: the
 *                controller's HOST_CTL CDTEST bit forces "card present".
 *   SDC2 pad     TLMM 0x01000000 + 0x109000 = 0x01109000 (CMD bits 12:11,
 *                DATA bits 10:9; other bits preserved).  Must not be confused
 *                with the SDC1 pad page at +0x10a000.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define SDCC2_HC_PA          0x07864900u
#define SDCC2_HC_OFF         0x900u
#define SDCC2_CORE_PA        0x07864000u
#define SDCC2_GCC_BASE       0x01800000u
#define SDCC2_GCC_BCR        0x01843000u
#define SDCC2_GCC_RCG        0x01843004u
#define SDCC2_GCC_CFG        (SDCC2_GCC_RCG + 0x04u)
#define SDCC2_GCC_M          (SDCC2_GCC_RCG + 0x08u)
#define SDCC2_GCC_N          (SDCC2_GCC_RCG + 0x0cu)
#define SDCC2_GCC_D          (SDCC2_GCC_RCG + 0x10u)
#define SDCC2_GCC_APPS_CBCR  0x01843018u
#define SDCC2_GCC_AHB_CBCR   0x0184301cu
#define SDCC2_CD_GPIO        133u
#define SDCC2_TLMM_GPIO_CFG  0x01085000u
#define SDCC2_TLMM_GPIO_IN   0x01085004u
#define SDCC2_PAD_PA         0x01109000u
#define SDCC2_PAD_POR        0x00000bdbu  /* expected P1d board state (pull-down) */
#define SDCC2_PAD_PULL_MASK  0x00001e00u  /* CMD bits 12:11 | DATA bits 10:9 */
#define SDCC2_PAD_PULL_UP    0x00001e00u  /* 3 = pull-up for both fields */
#define SDCC2_BLK            512u
#define SDCC2_XFER_HZ        19200000u   /* XO / 1; <= 25 MHz default speed */
#define SDCC2_READ_BLOCKS    3u          /* LBA 0, 1, 2 */

#define SDCC2_TRACE_N        24u
#define SDCC2_STEPS_N        24u

/* Optional observer. Publish stages before the first potentially blocking
 * access. The board adapter can also report GCC stages before HC is live. */
enum sd_event { SD_STAGE, SD_SAMPLE, SD_COMMAND, SD_RESPONSE };
typedef struct {
    void (*event)(void *arg, enum sd_event kind, const char *label, uint32_t value);
    void *arg;
} SdMonitor;

static inline void sd_report(const SdMonitor *m, enum sd_event kind,
                             const char *label, uint32_t value) {
    if (m) m->event(m->arg, kind, label, value);
}

struct sdcc2_ops {
    uint32_t (*rd32)(void *ctx, uint32_t off);
    uint16_t (*rd16)(void *ctx, uint32_t off);
    uint8_t  (*rd8)(void *ctx, uint32_t off);
    void (*wr32)(void *ctx, uint32_t off, uint32_t v);
    void (*wr16)(void *ctx, uint32_t off, uint16_t v);
    void (*wr8)(void *ctx, uint32_t off, uint8_t v);
    uint32_t (*crd32)(void *ctx, uint32_t off);   /* Qualcomm SDCC core registers */
    void (*cwr32)(void *ctx, uint32_t off, uint32_t v);
    uint64_t (*us)(void *ctx);                    /* monotonic microseconds */
    void (*delay_us)(void *ctx, uint32_t us);     /* optional */
    int (*set_clock)(void *ctx, uint32_t hz);     /* GCC SD clock rate, 0 = ok */
    int (*card_present)(void *ctx);               /* 1 present, 0 absent, <0 unknown */
    int (*clocks_init)(void *ctx);                /* optional: GCC block reset + AHB branch, 0 = ok */
    /* Optional card-slot pad bias access (SDCC2_PAD_PA, 32-bit).  NULL on
     * boards without the pull-up requirement.  pad_write must be ordered. */
    uint32_t (*pad_read)(void *ctx);
    void (*pad_write)(void *ctx, uint32_t v);
};

enum {
    SDCC2_OK = 0,
    SDCC2_ERR_ARG = -1,
    SDCC2_ERR_NO_OPS = -2,
    SDCC2_ERR_NOCARD = -3,
    SDCC2_ERR_RESET = -4,
    SDCC2_ERR_CLOCK = -5,
    SDCC2_ERR_INHIBIT = -6,
    SDCC2_ERR_CMD_TIMEOUT = -7,
    SDCC2_ERR_CMD_ERROR = -8,
    SDCC2_ERR_CMD8 = -9,
    SDCC2_ERR_ACMD41 = -10,
    SDCC2_ERR_RCA = -11,
    SDCC2_ERR_DATA = -12,
    SDCC2_ERR_STATE = -13,
    SDCC2_ERR_UNSUPPORTED = -14,
    SDCC2_ERR_POWER = -15,
    SDCC2_ERR_PAD_SKIP = -16,     /* pad not in expected P1d state: untouched */
    SDCC2_ERR_PAD_WRITE = -17,    /* pull-up write readback mismatch */
    SDCC2_ERR_PAD_RESTORE = -18,  /* restore write readback mismatch */
};

typedef struct {
    uint32_t rca;
    uint32_t ocr;
    uint32_t cid[4];        /* unpacked 128-bit CID, cid[0] = bits 127..96 */
    uint32_t csd[4];        /* unpacked 128-bit CSD */
    uint32_t sectors;       /* 512-byte sectors from CSD (0 = undecodable) */
    uint8_t  csd_structure; /* CSD bits 127..126: 0 = v1/SDSC, 1 = v2/SDHC */
    uint8_t  sd_v2;         /* CMD8 echoed 0x1AA */
    uint8_t  high_capacity; /* OCR CCS bit 30 */
    uint8_t  present;       /* 1 present, 2 unknown */
} Sdcc2Info;

typedef struct {
    const struct sdcc2_ops *ops;
    void *ctx;
    const SdMonitor *monitor;
    uint8_t *buf;           /* caller-provided 512-byte block buffer */
    Sdcc2Info info;
    bool identified;
    bool has_error;
    int err;
    uint8_t err_cmd;
    uint32_t err_int, err_ps, err_resp;
    uint8_t trace_cmd[SDCC2_TRACE_N];
    int16_t trace_res[SDCC2_TRACE_N];
    uint32_t trace_int[SDCC2_TRACE_N];
    uint32_t trace_resp[SDCC2_TRACE_N];
    unsigned ntrace;
    char steps[SDCC2_STEPS_N];
    unsigned nsteps;
    /* Card-slot pad bias experiment state (see sdcc2_pad_apply/restore). */
    bool     pad_used;      /* board supplied pad_read + pad_write */
    bool     pad_begun;     /* pad_apply ran (result cached in pad_apply_res) */
    bool     pad_skipped;   /* original != SDCC2_PAD_POR, nothing written */
    bool     pad_applied;   /* pull-up write readback matched */
    bool     pad_end_done;  /* pad_restore ran (result cached) */
    bool     pad_restored;  /* restore write readback equals pad_orig */
    uint32_t pad_orig;      /* PAD value before any write */
    uint32_t pad_on;        /* PAD readback after the pull-up write */
    uint32_t pad_back;      /* PAD readback after the restore write */
    int      pad_apply_res;
    int      pad_end_res;
} Sdcc2;

void sdcc2_init(Sdcc2 *d, const struct sdcc2_ops *ops, void *ctx, uint8_t *buf512);
/* Card-slot CMD/DATA bias: only if the board provides pad hooks, the pad is
 * 0x00000BDB, writes pull-up (0x00001FDB) and reads back; anything else is
 * left untouched.  Idempotent; sdcc2_identify() calls it automatically.
 * Returns SDCC2_OK / SDCC2_ERR_PAD_SKIP / SDCC2_ERR_PAD_WRITE. */
int sdcc2_pad_apply(Sdcc2 *d);
/* Write the original bias bits back (other pad bits preserved) and read back.
 * Idempotent; called automatically when identify fails.  Callers MUST call it
 * after a successful identify/reads before leaving the card slot idle.
 * Returns SDCC2_OK / SDCC2_ERR_PAD_RESTORE. */
int sdcc2_pad_restore(Sdcc2 *d);
/* ARM32 tiffany adapter. Its MMIO callbacks take the monitor as context. */
void sdcc2_board_init(Sdcc2 *d, struct sdcc2_ops *ops, SdMonitor *monitor, uint8_t *buf512);
uint32_t sdcc2_cd_raw(void);
void sdcc2_delay(uint32_t us);
/* Controller reset/clock/power + SD card identification.  No card writes. */
int sdcc2_identify(Sdcc2 *d);
/* CMD17 single-block read of one 512-byte sector into d->buf.  No card writes. */
int sdcc2_read_block(Sdcc2 *d, uint32_t lba);
/* Bits [start + size - 1 : start] of a 128-bit CID/CSD held as above. */
uint32_t sdcc2_bits(const uint32_t r[4], unsigned start, unsigned size);
/* Capacity in 512-byte sectors from a CSD (v1 SDSC or v2 SDHC); 0 if invalid. */
uint32_t sdcc2_csd_sectors(const uint32_t csd[4], uint8_t *structure);
/* Standard CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320). */
uint32_t sdcc2_crc32(const uint8_t *p, unsigned n);
