/* Only the guarded build can write to physical media. */
static LCK_GRP_DECLARE(tif_grp, "tiffany_ro");
static LCK_MTX_DECLARE(tif_lock, &tif_grp);
static TifCard tif_card;
static dev_t tif_dev;
static uint32_t tif_unit = DEV_BSIZE;
static uint32_t tif_ready, tif_ios, tif_reads, tif_refused, tif_errors;
#if defined(TIFFANY_P50_GUARDED) || defined(TIFFANY_P50_COW)
static uint32_t tif_writes;
#endif

void TIF_HEARTBEAT(void);

void
TIF_HEARTBEAT(void)
{
    if (!__atomic_load_n(&tif_ready, __ATOMIC_ACQUIRE))
        return;
    char name[32] = {0};
    proc_name(1, name, sizeof(name));
    printf("TIFFANY ROOT pid1=%s io=%u sectors=%u denied=%u err=%u\n",
        name[0] ? name : "-", __atomic_load_n(&tif_ios, __ATOMIC_RELAXED),
        __atomic_load_n(&tif_reads, __ATOMIC_RELAXED),
        __atomic_load_n(&tif_refused, __ATOMIC_RELAXED),
        __atomic_load_n(&tif_errors, __ATOMIC_RELAXED));
#ifdef TIFFANY_P50_GUARDED
    printf("TIFFANY P50 state=%u written=%u\n",
        __atomic_load_n(&tif_card.tif_write_state, __ATOMIC_ACQUIRE),
        __atomic_load_n(&tif_writes, __ATOMIC_RELAXED));
#elif defined(TIFFANY_P50_COW)
    printf("TIFFANY RAM pages=%u/%u sectors=%u full=%u\n",
        __atomic_load_n(&tif_used, __ATOMIC_RELAXED), TIF_COW_SLOTS,
        __atomic_load_n(&tif_writes, __ATOMIC_RELAXED),
        __atomic_load_n(&tif_cow_full, __ATOMIC_RELAXED));
#endif
}

static int
tif_deny(void)
{
    __atomic_fetch_add(&tif_refused, 1, __ATOMIC_RELAXED);
    return EROFS;
}

static int
tif_open(dev_t dev, int flags, __unused int type, __unused struct proc *p)
{
    if (minor(dev) != 0 || !__atomic_load_n(&tif_ready, __ATOMIC_ACQUIRE))
        return ENXIO;
#if defined(TIFFANY_P50_GUARDED) || defined(TIFFANY_P50_COW)
    if (tif_armed(&tif_card))
        return 0;
#endif
    return (flags & FWRITE) ? tif_deny() : 0;
}

static int
tif_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
    return 0;
}

static void
tif_strategy(buf_t bp)
{
    uint32_t count = buf_count(bp), left = count;
    uint64_t blk = (uint64_t)buf_blkno(bp);
    uint32_t unit = __atomic_load_n(&tif_unit, __ATOMIC_RELAXED);
    bool read = (buf_flags(bp) & B_READ) != 0;
    int error = 0;
    caddr_t addr = NULL;

    if (!__atomic_load_n(&tif_ready, __ATOMIC_ACQUIRE)) {
        error = ENXIO;
    } else if (!tif_valid_request(read, blk, unit, count)
#if defined(TIFFANY_P50_GUARDED) || defined(TIFFANY_P50_COW)
        && (read || !tif_valid_write(&tif_card, blk, unit, count))
#endif
        ) {
        error = read ? EINVAL : tif_deny();
    } else if (count) {
        if (buf_map(bp, &addr)) {
            error = EIO;
        } else {
            lck_mtx_lock(&tif_lock);
            int rc;
#if defined(TIFFANY_P50_GUARDED) || defined(TIFFANY_P50_COW)
            if (!read) {
                rc = tif_write_bytes(&tif_card, blk * unit, (uint8_t *)addr, &left);
                __atomic_fetch_add(&tif_writes, (count - left) / TIF_BLOCK, __ATOMIC_RELAXED);
            } else
#endif
            {
                rc = tif_read_bytes(&tif_card, blk * unit, (uint8_t *)addr, &left);
                __atomic_fetch_add(&tif_reads, (uint32_t)(((uint64_t)(count - left) + 511) / 512),
                    __ATOMIC_RELAXED);
            }
            __atomic_fetch_add(&tif_ios, 1, __ATOMIC_RELAXED);
            if (rc) {
#ifdef TIFFANY_P50_GUARDED
                if (tif_armed(&tif_card))
                    __atomic_store_n(&tif_card.tif_write_state, 2, __ATOMIC_RELEASE);
#endif
                error = EIO;
#ifdef TIFFANY_P50_COW
                if (!read && rc == ENOSPC)
                    error = ENOSPC;
#endif
                if (__atomic_fetch_add(&tif_errors, 1, __ATOMIC_RELAXED) < 4) {
                    printf("TIFFANY ROOT %s rc=%d lba=%u int=%x\n", read ? "read" : "write", rc,
                        TIF_FIRST + (uint32_t)((blk * unit + count - left) / 512), tif_card.err_int);
                }
            }
            lck_mtx_unlock(&tif_lock);
            buf_unmap(bp);
        }
    }
    buf_setresid(bp, left);
    if (error)
        buf_seterror(bp, error);
    buf_biodone(bp);
}

static int
tif_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int flag, __unused struct proc *p)
{
    uint32_t *u = (uint32_t *)data;
    uint64_t *v = (uint64_t *)data;
    uint32_t unit = __atomic_load_n(&tif_unit, __ATOMIC_RELAXED);
    switch (cmd) {
    case DKIOCGETBLOCKSIZE: *u = unit; return 0;
    case DKIOCSETBLOCKSIZE:
        if (!tif_valid_request(true, 0, *u, 0))
            return EINVAL;
        __atomic_store_n(&tif_unit, *u, __ATOMIC_RELAXED);
        return 0;
    case DKIOCGETPHYSICALBLOCKSIZE: *u = TIF_BLOCK; return 0;
    case DKIOCGETBLOCKCOUNT: *v = TIF_BYTES / unit; return 0;
    case DKIOCGETMAXBLOCKCOUNTREAD: *v = 65536u / unit; return 0;
#if defined(TIFFANY_P50_GUARDED) || defined(TIFFANY_P50_COW)
    case DKIOCISWRITABLE: *u = tif_armed(&tif_card); return 0;
    case DKIOCGETMAXBLOCKCOUNTWRITE: *v = tif_armed(&tif_card) ? 65536u / unit : 0; return 0;
    case DKIOCSYNCHRONIZE:
    case DKIOCSYNCHRONIZECACHE: {
        /* All writes are synchronous. RAM contents never reach the card. */
        lck_mtx_lock(&tif_lock);
#ifdef TIFFANY_P50_GUARDED
        int rc = __atomic_load_n(&tif_card.tif_write_state, __ATOMIC_ACQUIRE) == 2 ? EIO : 0;
#else
        int rc = 0;
#endif
        lck_mtx_unlock(&tif_lock);
        return rc;
    }
#else
    case DKIOCISWRITABLE: *u = 0; return 0;
    case DKIOCSYNCHRONIZE:
    case DKIOCSYNCHRONIZECACHE: return 0;
    case DKIOCGETMAXBLOCKCOUNTWRITE: *v = 0; return 0;
#endif
    case DKIOCGETMAXSEGMENTCOUNTREAD:
    case DKIOCGETMAXSEGMENTCOUNTWRITE: *v = 1; return 0;
    default: return ENOTTY;
    }
}

static int
tif_psize(__unused dev_t dev)
{
    return (int)(TIF_BYTES / __atomic_load_n(&tif_unit, __ATOMIC_RELAXED));
}

static const struct bdevsw tif_bdevsw = {
    .d_open = tif_open,
    .d_close = tif_close,
    .d_strategy = tif_strategy,
    .d_ioctl = tif_ioctl,
    .d_dump = eno_dump,
    .d_psize = tif_psize,
    .d_type = D_DISK,
};
