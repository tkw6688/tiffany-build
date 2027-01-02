#include "tiffany_metadata.h"
#if !defined(TIFFANY) || !TIFFANY
#error "Tiffany only"
#endif
typedef struct emmc TifCard;
#ifdef TIFFANY_P50_COW
#include <kern/kalloc.h>
static const uint8_t *tif_cow_lookup(uint32_t lba);
#endif

static int
tif_load(TifCard *card, uint32_t lba, const uint8_t **src)
{
#ifdef TIFFANY_P50_COW
    *src = tif_cow_lookup(lba);
    if (*src)
        return 0;
#endif
    int rc = emmc_read(card, lba, 1);
    *src = card->bounce;
    return rc;
}

#define TIF_HEARTBEAT tiffany_p50_heartbeat
#include "tiffany_p50.inc"
#ifdef TIFFANY_P50_GUARDED
#include "tiffany_guarded.h"
#endif
#ifdef TIFFANY_P50_COW
#include "tiffany_cow.h"

static void
tif_cow_release(void)
{
    for (unsigned i = 0; i < TIF_COW_MIB; ++i) {
        if (tif_pool[i])
            kfree_data(tif_pool[i], TIF_COW_CHUNK);
    }
    if (tif_index)
        kfree_data(tif_index, TIF_COW_INDEX_BYTES);
}

static int
tif_cow_reserve(void)
{
    for (unsigned i = 0; i < TIF_COW_MIB; ++i) {
        tif_pool[i] = kalloc_data(TIF_COW_CHUNK, Z_WAITOK | Z_ZERO);
        if (!tif_pool[i]) {
            tif_cow_release();
            return ENOMEM;
        }
    }
    tif_index = kalloc_data(TIF_COW_INDEX_BYTES, Z_WAITOK | Z_ZERO);
    if (!tif_index) {
        tif_cow_release();
        return ENOMEM;
    }
    return 0;
}
#endif
#include "tiffany_ro_bsd.inc"

int
vince_emmc_rootdev(dev_t *dev)
{
    static uint32_t bounce[128];
    struct tiffany_card gpt;
    uint32_t on = 0, rw = 0, test = 1, log = 1, rootrw = 0, writable = 0;
    uint64_t identity;
    if (__atomic_load_n(&tif_ready, __ATOMIC_ACQUIRE)) {
        *dev = tif_dev;
        return 0;
    }
    if (!PE_parse_boot_argn("tifp50", &on, sizeof(on)) || on != 1 ||
        !PE_parse_boot_argn("rootrw", &rootrw, sizeof(rootrw)) ||
        !PE_parse_boot_argn("emmcrw", &rw, sizeof(rw)) ||
        !PE_parse_boot_argn("emmcwritetest", &test, sizeof(test)) || test ||
        !PE_parse_boot_argn("vincelog", &log, sizeof(log)) || log)
        return EINVAL;

#ifdef TIFFANY_P50_GUARDED
    uint32_t hi = 0, lo = 0;
    if (!PE_parse_boot_argn("tifid0", &hi, sizeof(hi)) ||
        !PE_parse_boot_argn("tifid1", &lo, sizeof(lo)) ||
        !PE_parse_boot_argn("tifwrite", &writable, sizeof(writable)) ||
        writable > 1 || rw != writable || rootrw != writable)
        return EINVAL;
    identity = ((uint64_t)hi << 32) | lo;
    printf("TIFFANY ROOT start SDCC1 guarded rw=%u\n", writable);
#else
    uint32_t hx = 0;
    if (rw || !PE_parse_boot_argn("tifhx", &hx, sizeof(hx)) || hx != TIF_HX_CRC)
        return EINVAL;
    identity = hx;
#ifdef TIFFANY_P50_COW
    uint32_t cow = 0, media = 1;
    if (rootrw != 1 || !PE_parse_boot_argn("tifcow", &cow, sizeof(cow)) || cow != 1 ||
        !PE_parse_boot_argn("tifwrite", &media, sizeof(media)) || media)
        return EINVAL;
    printf("TIFFANY ROOT start SDCC1 read-only + RAM overlay\n");
#else
    if (rootrw)
        return EINVAL;
    printf("TIFFANY ROOT start SDCC1 PIO read-only\n");
#endif
#endif
    ve.core = ml_io_map(VE_CORE_PA, VE_MAP_SIZE);
    ve.gcc = ml_io_map(VE_GCC_PA, VE_MAP_SIZE);
    if (!ve.core || !ve.gcc)
        return ENOMEM;
    tif_card.ops = &ve_ops;
    tif_card.priv = (void *)(ve.core + VE_HC_OFF);
    tif_card.bounce = (uint8_t *)bounce;
    int rc = tiffany_probe_card(&tif_card, &gpt);
    if (!rc)
        rc = tif_check_p50(&tif_card, &gpt, identity, writable);
    printf("TIFFANY P50 rc=%d cmd=%u int=%x\n", rc, (unsigned)tif_card.err_cmd, tif_card.err_int);
    if (rc)
        return EIO;

#ifdef TIFFANY_P50_COW
    if (tif_cow_reserve())
        return ENOMEM;
#endif
    int bmaj = bdevsw_add(-1, &tif_bdevsw);
    if (bmaj < 0) {
#ifdef TIFFANY_P50_COW
        tif_cow_release();
#endif
        return ENXIO;
    }
    tif_dev = makedev(bmaj, 0);
#ifdef TIFFANY_P50_GUARDED
    __atomic_store_n(&tif_card.tif_write_state, writable, __ATOMIC_RELEASE);
#endif
    devfs_make_node(tif_dev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0400, "emmcroot0");
    __atomic_store_n(&tif_ready, 1, __ATOMIC_RELEASE);
    *dev = tif_dev;
    return 0;
}
#endif /* VINCE */
