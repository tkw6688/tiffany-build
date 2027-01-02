/* SDCC2 only. The legacy symbol is the entry called by IOFindBSDRoot. */
#define TIF_HEARTBEAT tiffany_sd_heartbeat
#include "tiffany_ro_bsd.inc"

int
vince_emmc_rootdev(dev_t *dev)
{
    static struct sdcc2_ops ops;
    static uint8_t block[SDCC2_BLK];
    struct tiffany_sd_result v = {0};
    uint32_t enable = 0, rw = 1, test = 1, log = 1, rootrw = 1, hx = 0;

    if (__atomic_load_n(&tif_ready, __ATOMIC_ACQUIRE)) {
        *dev = tif_dev;
        return 0;
    }
    if (!PE_parse_boot_argn("tifsd", &enable, sizeof(enable)) || enable != 1 ||
        !PE_parse_boot_argn("tifhx", &hx, sizeof(hx)) || !hx ||
        !PE_parse_boot_argn("rootrw", &rootrw, sizeof(rootrw)) || rootrw ||
        !PE_parse_boot_argn("emmcrw", &rw, sizeof(rw)) || rw ||
        !PE_parse_boot_argn("emmcwritetest", &test, sizeof(test)) || test ||
        !PE_parse_boot_argn("vincelog", &log, sizeof(log)) || log)
        return EINVAL;

    printf("TIFFANY ROOT start SDCC2 PIO read-only\n");
    sd_core_va = ml_io_map(SDCC2_CORE_PA, 4096);
    sd_clock_va = ml_io_map(SDCC2_GCC_BCR, 4096);
    sd_pad_va = ml_io_map(SDCC2_PAD_PA, 4096);
    if (!sd_core_va || !sd_clock_va || !sd_pad_va)
        return ENOMEM;
    sdcc2_board_init(&tif_card, &ops, NULL, block);
    int rc = sdcc2_identify(&tif_card);
    if (!rc)
        rc = tif_sd_volume(&tif_card, &v);
    if (!rc && !tif_root_matches(&v, hx))
        rc = 28;
    printf("TIFFANY ROOT rc=%d len=%u HX=%x/%x\n", rc, v.sectors, v.primary, v.alternate);
    if (rc) {
        printf("TIFFANY ROOT cmd=%u int=%x\n", (unsigned)tif_card.err_cmd, tif_card.err_int);
        sdcc2_pad_restore(&tif_card);
        return EIO;
    }
    int bmaj = bdevsw_add(-1, &tif_bdevsw);
    if (bmaj < 0) {
        sdcc2_pad_restore(&tif_card);
        return ENXIO;
    }
    tif_dev = makedev(bmaj, 0);
    devfs_make_node(tif_dev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0400, "sdroot0");
    __atomic_store_n(&tif_ready, 1, __ATOMIC_RELEASE);
    *dev = tif_dev;
    return 0;
}
#endif /* VINCE */
