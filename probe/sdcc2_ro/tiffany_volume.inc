/* Only the SDHC capacity and single-partition layouts used on this board.
 * Read a maximum of three fixed metadata sectors. No partition enumeration. */
struct tiffany_sd_result {
    uint32_t reads, start, sectors, primary, alternate, crc;
};

static uint32_t
tif_le32(const uint8_t *b)
{
    return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static int
tif_hfsx(const uint8_t *b, uint32_t sectors)
{
    return tif_le32(b) == 0x05005848u && __builtin_bswap32(tif_le32(b + 40)) == 4096u &&
        __builtin_bswap32(tif_le32(b + 44)) == sectors / 8u;
}

static int
tif_sd_volume(Sdcc2 *card, struct tiffany_sd_result *out)
{
    const uint8_t *b = card->buf;
    if (!card->info.high_capacity || card->info.sectors != 31260672u)
        return 21;
    if (sdcc2_read_block(card, 0))
        return 22;
    out->reads++;
    out->crc = sdcc2_crc32(b, 512);
    out->start = tif_le32(b + 454);
    out->sectors = tif_le32(b + 458);
    if (b[510] != 0x55 || b[511] != 0xaa || b[450] != 0xaf || b[466] || b[482] || b[498] ||
        out->start != 2048u || (out->sectors != 6291456u && out->sectors != 29360128u) ||
        out->sectors > card->info.sectors - out->start)
        return 23;
    if (sdcc2_read_block(card, 2050u))
        return 24;
    out->reads++;
    out->primary = sdcc2_crc32(b, 512);
    if (!tif_hfsx(b, out->sectors))
        return 25;
    if (sdcc2_read_block(card, out->start + out->sectors - 2u))
        return 26;
    out->reads++;
    out->alternate = sdcc2_crc32(b, 512);
    return tif_hfsx(b, out->sectors) ? 0 : 27;
}
