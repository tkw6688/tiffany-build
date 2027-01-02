/* Only expose the 14 GiB HFSX volume, never the entire backing device. */
#define TIF_BLOCK 512u
#define TIF_SECTORS 29360128u
#define TIF_BYTES ((uint64_t)TIF_SECTORS * TIF_BLOCK)

/* Check the block number before multiplying. A negative daddr_t, converted
 * to uint64_t, also fails the comparison. Allow a zero-byte read at EOF. */
static bool
tif_valid_request(bool read, uint64_t blk, uint32_t unit, uint32_t bytes)
{
    return read && unit >= TIF_BLOCK && unit <= 4096 && !(unit & (unit - 1)) &&
        blk <= TIF_BYTES / unit && bytes <= TIF_BYTES - blk * unit;
}

static int
tif_read_bytes(TifCard *card, uint64_t offset, uint8_t *dst, uint32_t *remaining)
{
    if (offset > TIF_BYTES || *remaining > TIF_BYTES - offset)
        return -1;
    while (*remaining) {
        uint32_t lba = TIF_FIRST + (uint32_t)(offset / TIF_BLOCK);
        uint32_t skip = (uint32_t)(offset % TIF_BLOCK);
        uint32_t n = TIF_BLOCK - skip;
        if (n > *remaining)
            n = *remaining;
        const uint8_t *src;
        int rc = tif_load(card, lba, &src);
        if (rc)
            return rc;
        for (uint32_t i = 0; i < n; i++)
            dst[i] = src[skip + i];
        dst += n;
        offset += n;
        *remaining -= n;
    }
    return 0;
}
