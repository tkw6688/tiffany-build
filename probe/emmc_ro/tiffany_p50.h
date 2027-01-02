/* SDCC1 only. Fixed geometry of the 64 GB Tiffany validated in Android.
 * No LBA from untrusted media is ever submitted to the controller. */
#pragma once
#include <stdint.h>

#define TIF_FIRST 30147600u
#define TIF_END 122142687u
#define TIF_CARD_SECTORS 122142720u
#define TIF_HX_CRC 0x61990a35u

static inline int
tif_allowed_sector(uint32_t lba)
{
    return (lba >= 1 && lba <= 14) || (lba >= TIF_END && lba < TIF_END + 13) ||
        lba == TIF_CARD_SECTORS - 1 ||
        (lba >= TIF_FIRST && lba < TIF_FIRST + 29360128u);
}
