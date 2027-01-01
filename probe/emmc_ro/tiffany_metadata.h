/* Tiffany metadata reader shared by the host model and the XNU PIO probe. */
#pragma once
#include <stdint.h>

struct tiffany_card {
    uint32_t sectors;
    uint32_t entries;
    uint32_t table_crc;
    uint32_t completed_reads;
};

/* The transport must perform exactly one 512-byte PIO read on success.
 * CMD8 reads EXT_CSD. CMD17 reads a single user-area sector.
 * No other operation, retry, or block-device interface is requested here. */
typedef int (*tiffany_read_sector)(void *context, uint32_t cmd, uint32_t arg,
                                   uint8_t bytes[512]);

enum tiffany_result {
    TIFFANY_HEADERS_OK = 0,
    TIFFANY_IO_ERROR = 1,
    TIFFANY_BAD_MEDIA = 2,
    TIFFANY_BAD_PRIMARY = 3,
    TIFFANY_BAD_BACKUP = 4,
    TIFFANY_HEADERS_DISAGREE = 5,
};

int tiffany_read_metadata(tiffany_read_sector read_sector, void *context, struct tiffany_card *out);
struct emmc;
int tiffany_probe_card(struct emmc *e, struct tiffany_card *out);
