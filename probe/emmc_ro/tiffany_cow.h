/* Volatile per-sector overlay for a fixed, read-only HFSX source.
 * tif_lock serializes all access after publication. No allocation in strategy.
 * The low 24 bits of each map entry hold a 1-based slot. High bits tell
 * which sectors in that slot are valid. Untouched sectors still use PIO. */
#ifdef TIFFANY_P50_GUARDED
#error "RAM overlay and physical writes are mutually exclusive"
#endif
#define TIF_COW_MIB 96u
#define TIF_COW_CHUNK (1u << 20)
#define TIF_COW_SLOTS (TIF_COW_MIB * 256u)
#define TIF_COW_INDEX_BYTES ((TIF_SECTORS / 8u) * sizeof(uint32_t))
_Static_assert(TIF_BLOCK == 512 && !(TIF_SECTORS % 8u), "expected whole 4 KiB pages");
static uint32_t *tif_index;
static uint8_t *tif_pool[TIF_COW_MIB];
static uint32_t tif_used;
static uint32_t tif_cow_full;

static bool
tif_armed(const TifCard *card)
{
    (void)card;
    return tif_index != NULL;
}

static bool
tif_valid_write(const TifCard *card, uint64_t blk, uint32_t unit, uint32_t bytes)
{
    return tif_armed(card) && bytes && !(bytes % TIF_BLOCK) &&
        tif_valid_request(true, blk, unit, bytes);
}

static uint8_t *
tif_sector_ptr(uint32_t entry, uint32_t sector)
{
    uint32_t slot = (entry & 0xffffffu) - 1u;
    return tif_pool[slot / 256u] + (slot % 256u) * 4096u + (sector % 8u) * TIF_BLOCK;
}

static const uint8_t *
tif_cow_lookup(uint32_t lba)
{
    if (!tif_index || !tif_volume_sector(lba))
        return NULL;
    uint32_t sector = lba - TIF_FIRST;
    uint32_t entry = tif_index[sector / 8u];
    if (!(entry & (1u << (24u + sector % 8u))))
        return NULL;
    return tif_sector_ptr(entry, sector);
}

static int
tif_write_bytes(TifCard *card, uint64_t offset, const uint8_t *src, uint32_t *remaining)
{
    if (offset % TIF_BLOCK || !tif_valid_write(card, offset / TIF_BLOCK, TIF_BLOCK, *remaining))
        return EINVAL;
    /* Count new pages first. An over-budget buffer changes no bytes. */
    uint32_t first = (uint32_t)(offset / 4096u);
    uint32_t last = (uint32_t)((offset + *remaining - 1) / 4096u);
    uint32_t used = __atomic_load_n(&tif_used, __ATOMIC_RELAXED);
    uint32_t available = TIF_COW_SLOTS - used;
    for (uint32_t i = first; i <= last; ++i) {
        if (!tif_index[i]) {
            if (!available) {
                __atomic_store_n(&tif_cow_full, 1, __ATOMIC_RELAXED);
                return ENOSPC;
            }
            --available;
        }
    }
    uint32_t sector = (uint32_t)(offset / TIF_BLOCK);
    while (*remaining) {
        uint32_t *entry = &tif_index[sector / 8u];
        if (!*entry)
            *entry = ++used;
        uint8_t *dst = tif_sector_ptr(*entry, sector);
        for (uint32_t i = 0; i < TIF_BLOCK; ++i)
            dst[i] = src[i];
        *entry |= 1u << (24u + sector % 8u);
        src += TIF_BLOCK;
        *remaining -= TIF_BLOCK;
        ++sector;
    }
    __atomic_store_n(&tif_used, used, __ATOMIC_RELAXED);
    return 0;
}
