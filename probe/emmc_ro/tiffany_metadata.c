#include "tiffany_metadata.h"

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t le64(const uint8_t *p)
{
    return le32(p) | ((uint64_t)le32(p + 4) << 32);
}

static uint32_t header_crc(const uint8_t *p)
{
    uint32_t crc = ~0u;
    for (unsigned i = 0; i < 92; ++i) {
        if (i < 16 || i >= 20)
            crc ^= p[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
    return ~crc;
}

/* Accept only conventional 512-byte GPT geometry. Never use a media-supplied
 * table address or backup pointer as a read request. */
static int valid(const uint8_t *p, uint64_t last, int backup)
{
    if (le64(p) != 0x5452415020494645ull || le32(p + 8) != 0x10000 ||
        le32(p + 12) != 92 || le32(p + 20) || header_crc(p) != le32(p + 16))
        return 0;
    if (le64(p + 24) != (backup ? last : 1) || le64(p + 32) != (backup ? 1 : last))
        return 0;
    uint32_t count = le32(p + 80);
    /* Xiaomi also uses 52 slots in a reserved 16 KiB GPT table area. */
    if ((count != 52 && count < 128) || count > 4096 || le32(p + 84) != 128)
        return 0;
    uint64_t blocks = count == 52 ? 32u : (count + 3u) / 4u;
    if (last < 2 * blocks + 3 || le64(p + 72) != (backup ? last - blocks : 2))
        return 0;
    uint64_t low = le64(p + 40), high = le64(p + 48);
    return low >= 2 + blocks && low <= high && high < last - blocks;
}

int tiffany_read_metadata(tiffany_read_sector read_sector, void *context, struct tiffany_card *out)
{
    uint8_t primary[512], other[512];
    out->sectors = out->entries = out->table_crc = out->completed_reads = 0;
    if (read_sector(context, 8, 0, other))
        return TIFFANY_IO_ERROR;
    ++out->completed_reads;
    uint32_t sectors = le32(other + 212);
    if (sectors < 68 || other[61] != 0 || (other[179] & 7) != 0)
        return TIFFANY_BAD_MEDIA;
    if (read_sector(context, 17, 1, primary))
        return TIFFANY_IO_ERROR;
    ++out->completed_reads;
    if (!valid(primary, sectors - 1, 0))
        return TIFFANY_BAD_PRIMARY;
    if (read_sector(context, 17, sectors - 1, other))
        return TIFFANY_IO_ERROR;
    ++out->completed_reads;
    if (!valid(other, sectors - 1, 1))
        return TIFFANY_BAD_BACKUP;
    for (unsigned i = 40; i < 92; ++i)
        if ((i < 72 || i >= 80) && primary[i] != other[i])
            return TIFFANY_HEADERS_DISAGREE;
    /* The entry arrays were NOT read. Only their declared CRCs were compared. */
    out->sectors = sectors;
    out->entries = le32(primary + 80);
    out->table_crc = le32(primary + 88);
    return TIFFANY_HEADERS_OK;
}
