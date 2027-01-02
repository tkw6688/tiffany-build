/* Body of emmc_write. Serial PIO, no retries after ambiguous completion.
 * Cache must be off. DAT idle alone does not prove successful programming. */
    if (!tif_armed(e) || e->tif_cache || e->use_dma || count != 1 || !tif_volume_sector(lba))
        return ERR_INVAL;
    int rc = data_cmd(e, 24, (uint32_t)lba, 1, 1);
    if (!rc) {
        uint64_t end = e->ops->us(e) + 3000000;
        do {
            uint32_t status = emmc_status(e, 2);
            if (status & TIF_R1_FAILURE) {
                rc = ERR_IO;
                break;
            }
            if ((status & 0x1f00u) == 0x900u)
                return 0;
        } while (e->ops->us(e) < end);
        if (!rc)
            rc = ERR_TIMEOUT;
    }
    __atomic_store_n(&e->tif_write_state, 2, __ATOMIC_RELEASE);
    return rc;
