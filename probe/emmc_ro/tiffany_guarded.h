/* Included only in the guarded SDCC1 build, after the volume bounds checks. */
static bool
tif_valid_write(const TifCard *card, uint64_t blk, uint32_t unit, uint32_t bytes)
{
    return tif_armed(card) && bytes && !(bytes % TIF_BLOCK) &&
        tif_valid_request(true, blk, unit, bytes);
}

static int
tif_write_bytes(TifCard *card, uint64_t offset, const uint8_t *src, uint32_t *remaining)
{
    if (offset % TIF_BLOCK || !tif_valid_write(card, offset / TIF_BLOCK, TIF_BLOCK, *remaining))
        return -1;
    while (*remaining) {
        uint32_t lba = TIF_FIRST + (uint32_t)(offset / TIF_BLOCK);
        for (unsigned i = 0; i < TIF_BLOCK; ++i)
            card->bounce[i] = src[i];
        int rc = emmc_write(card, lba, 1);
        if (rc)
            return rc;
        offset += TIF_BLOCK;
        src += TIF_BLOCK;
        *remaining -= TIF_BLOCK;
    }
    return 0;
}
