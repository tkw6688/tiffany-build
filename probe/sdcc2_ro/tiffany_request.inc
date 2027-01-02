/* Board transport for the shared read-only root. */
#define TIF_FIRST 2048u
typedef Sdcc2 TifCard;

static int
tif_load(TifCard *card, uint32_t lba, const uint8_t **src)
{
    int rc = sdcc2_read_block(card, lba);
    *src = card->buf;
    return rc;
}

#include "tiffany_ro_request.h"

static bool
tif_root_matches(const struct tiffany_sd_result *v, uint32_t expected)
{
    return v->reads == 3 && v->start == TIF_FIRST && v->sectors == TIF_SECTORS &&
        expected != 0 && v->primary == expected && v->alternate == expected;
}
