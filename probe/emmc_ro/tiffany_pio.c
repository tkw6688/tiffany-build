/* Metadata acquisition is read-only in all profiles. */
#include "vince_emmc_hw.h"
#include "tiffany_metadata.h"
#ifndef TIFFANY_RO_TRANSPORT
#error "Requires the one-bit read-only eMMC transport"
#endif

static int read_one(void *context, uint32_t cmd, uint32_t arg, uint8_t data[512])
{
    struct emmc *e = context;
    if (e->use_dma)
        return -1;
    int rc;
    if (cmd == 8 && arg == 0) {
        rc = emmc_read_extcsd(e);
    } else if (cmd == 17) {
        rc = emmc_read(e, arg, 1);
    } else {
        return -1;
    }
    if (rc)
        return rc;
#ifdef TIFFANY_P50_GUARDED
    if (cmd == 8)
        e->tif_cache = e->bounce[33];
#endif
    for (unsigned i = 0; i < 512; ++i)
        data[i] = e->bounce[i];
    return 0;
}

/* Caller supplies a fresh bus and an aligned, private 512-byte PIO buffer.
 * No block interface, partition selection, mount, speed test or log thread. */
int tiffany_probe_card(struct emmc *e, struct tiffany_card *out)
{
    static const struct emmc_init_opts opts = { .set_vs = 1, .vs = 0xa9c };
    out->sectors = out->entries = out->table_crc = out->completed_reads = 0;
    if (!e || !e->ops || !e->bounce || ((uintptr_t)e->bounce & 3))
        return TIFFANY_BAD_MEDIA;
    emmc_init(e);
    if (emmc_full_init(e, &opts))
        return TIFFANY_IO_ERROR;
    if ((e->ocr & 0x60000000u) != 0x40000000u || e->use_dma)
        return TIFFANY_BAD_MEDIA;
    return tiffany_read_metadata(read_one, e, out);
}
