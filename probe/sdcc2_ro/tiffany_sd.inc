/* Included in the XNU SDCC2-only build. Never register the internal disk. */
int
vince_emmc_rootdev(__unused dev_t *dev)
{
    return ENXIO;
}

void tiffany_sd_heartbeat(void);

void
tiffany_sd_heartbeat(void)
{
    static struct tiffany_sd_result volume;
    static Sdcc2 card;
    static struct sdcc2_ops ops;
    static uint8_t block[512];
    static int rc = -99;
    static bool tried;

    if (!tried) {
        uint32_t enabled = 0, rw = 1, test = 1, log = 1;
        tried = true;
        if (!PE_parse_boot_argn("tifsd", &enabled, sizeof(enabled)) || enabled != 1 ||
            !PE_parse_boot_argn("emmcrw", &rw, sizeof(rw)) || rw ||
            !PE_parse_boot_argn("emmcwritetest", &test, sizeof(test)) || test ||
            !PE_parse_boot_argn("vincelog", &log, sizeof(log)) || log) {
            return;
        }
        printf("TIFFANY SD start SDCC2 PIO v2\n");
        sd_core_va = ml_io_map(SDCC2_CORE_PA, 4096);
        sd_clock_va = ml_io_map(SDCC2_GCC_BCR, 4096);
        sd_pad_va = ml_io_map(SDCC2_PAD_PA, 4096);
        if (!sd_core_va || !sd_clock_va || !sd_pad_va) {
            rc = 20;
        } else {
            sdcc2_board_init(&card, &ops, NULL, block);
            rc = sdcc2_identify(&card);
            if (!rc)
                rc = tif_sd_volume(&card, &volume);
            if (sdcc2_pad_restore(&card))
                rc = SDCC2_ERR_PAD_RESTORE;
        }
    }
    if (rc == -99)
        return;
    printf("TIFFANY SD rc=%d reads=%u card=%u start=%u len=%u\n",
        rc, volume.reads, card.info.sectors, volume.start, volume.sectors);
    printf("TIFFANY SD pad=%x/%x/%x cmd=%u int=%x\n", card.pad_orig, card.pad_on,
        card.pad_back, (unsigned)card.err_cmd, card.err_int);
    printf("TIFFANY SD MBR=%x HX=%x/%x\n", volume.crc, volume.primary, volume.alternate);
    if (rc) {
        printf("TIFFANY SD v2 ps=%x ocr=%x v2=%u trace=%u\n",
            card.err_ps, card.info.ocr, (unsigned)card.info.sd_v2, card.ntrace);
        unsigned i = card.ntrace > 4 ? card.ntrace - 4 : 0;
        for (; i < card.ntrace; i++)
            printf("SD cmd%u rc=%d st=%x resp=%x\n", (unsigned)card.trace_cmd[i],
                (int)card.trace_res[i], card.trace_int[i], card.trace_resp[i]);
    }
}
#endif /* VINCE */
