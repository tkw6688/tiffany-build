/* SDCC2 root only. No unpartitioned device or raw card addresses in BSD. */
#define TIF_FIRST 2048u
#define TIF_SECTORS 29360128u
#define TIF_BYTES ((uint64_t)TIF_SECTORS * SDCC2_BLK)

static bool
tif_root_matches(const struct tiffany_sd_result *v, uint32_t expected)
{
    return v->reads == 3 && v->start == TIF_FIRST && v->sectors == TIF_SECTORS &&
        expected != 0 && v->primary == expected && v->alternate == expected;
}

/* Check the block number before multiplying. A negative daddr_t, converted
 * to uint64_t, also fails the comparison. Allow a zero-byte read at EOF. */
static bool
tif_valid_request(bool read, uint64_t blk, uint32_t unit, uint32_t bytes)
{
    return read && unit >= SDCC2_BLK && unit <= 4096 && !(unit & (unit - 1)) &&
        blk <= TIF_BYTES / unit && bytes <= TIF_BYTES - blk * unit;
}

static int
tif_read_bytes(Sdcc2 *card, uint64_t offset, uint8_t *dst, uint32_t *remaining)
{
    if (offset > TIF_BYTES || *remaining > TIF_BYTES - offset)
        return SDCC2_ERR_ARG;
    while (*remaining) {
        uint32_t lba = TIF_FIRST + (uint32_t)(offset / SDCC2_BLK);
        uint32_t skip = (uint32_t)(offset % SDCC2_BLK);
        uint32_t n = SDCC2_BLK - skip;
        if (n > *remaining)
            n = *remaining;
        int rc = sdcc2_read_block(card, lba);
        if (rc)
            return rc;
        for (uint32_t i = 0; i < n; i++)
            dst[i] = card->buf[skip + i];
        dst += n;
        offset += n;
        *remaining -= n;
    }
    return 0;
}
