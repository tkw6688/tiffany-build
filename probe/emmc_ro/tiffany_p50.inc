/* Validate both complete GPT arrays and both HFSX volume headers before
 * allowing the read-only BSD entry point to publish a device. */
#include "tiffany_p50.h"
#include "tiffany_ro_request.h"
_Static_assert(TIF_FIRST + TIF_SECTORS < TIF_END, "volume exceeds p50");

static uint32_t
tif_crc(uint32_t crc, const uint8_t *p)
{
    for (unsigned i = 0; i < TIF_BLOCK; ++i) {
        crc ^= p[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
    return crc;
}

static uint64_t
tif_u64(const uint8_t *p)
{
    uint64_t n = 0;
    for (unsigned i = 0; i < 8; ++i)
        n |= (uint64_t)p[i] << (8 * i);
    return n;
}

static int
tif_entry_ok(const uint8_t *entry, unsigned slot)
{
    const char name[] = "userdata";
    uint64_t first = tif_u64(entry + 32), last = tif_u64(entry + 40);
    int used = tif_u64(entry) != 0 || tif_u64(entry + 8) != 0;
    if (slot > 50)
        return !used;
    if (!used || first < 34 || last < first)
        return 0;
    int userdata = 1;
    for (unsigned i = 0; i < 36; ++i)
        if (entry[56 + 2*i] != (i < sizeof(name)-1 ? name[i] : 0) || entry[57 + 2*i])
            userdata = 0;
    if (slot == 50)
        return userdata && first == TIF_FIRST && last == TIF_END - 1;
    return !userdata && last < TIF_FIRST;
}

static int
tif_check_p50(TifCard *card, const struct tiffany_card *gpt, uint32_t hx)
{
    uint8_t saved[TIF_BLOCK];
    const uint8_t *p;
    uint32_t crc = ~0u;
    if (gpt->sectors != TIF_CARD_SECTORS || gpt->entries != 52 ||
        gpt->completed_reads != 3 || hx != TIF_HX_CRC)
        return 30;
    /* Both reads share a bounce buffer. Keep a private copy before reading
     * the mirror. Byte equality and one CRC cover both complete arrays. */
    for (unsigned i = 0; i < 13; ++i) {
        if (tif_load(card, 2+i, &p))
            return 31;
        for (unsigned j = 0; j < TIF_BLOCK; ++j)
            saved[j] = p[j];
        if (tif_load(card, TIF_END+i, &p))
            return 32;
        for (unsigned j = 0; j < TIF_BLOCK; ++j)
            if (saved[j] != p[j])
                return 33;
        for (unsigned j = 0; j < 4; ++j)
            if (!tif_entry_ok(saved + j*128, 4*i+j+1))
                return 34;
        crc = tif_crc(crc, saved);
    }
    if (~crc != gpt->table_crc)
        return 35;
    for (unsigned i = 0; i < 2; ++i) {
        if (tif_load(card, TIF_FIRST + (i ? TIF_SECTORS-2 : 2), &p))
            return 36;
        if (p[0] != 'H' || p[1] != 'X' || p[2] || p[3] != 5 ||
            __builtin_bswap64(tif_u64(p + 40)) != ((4096ull << 32) | (TIF_SECTORS / 8u)) ||
            ~tif_crc(~0u, p) != hx)
            return 37;
        for (unsigned j = 0; j < TIF_BLOCK; ++j) {
            if (i && saved[j] != p[j])
                return 38;
            saved[j] = p[j];
        }
    }
    return 0;
}
