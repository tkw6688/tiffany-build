/* SDCC2 only. The legacy symbol is the entry called by IOFindBSDRoot. */
static LCK_GRP_DECLARE(tif_grp, "tiffany_sd");
static LCK_MTX_DECLARE(tif_lock, &tif_grp);
static Sdcc2 tif_card;
static dev_t tif_dev;
static uint32_t tif_unit = DEV_BSIZE;
static uint32_t tif_ready, tif_ios, tif_reads, tif_refused, tif_errors;

void tiffany_sd_heartbeat(void);

void
tiffany_sd_heartbeat(void)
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
    } else if (!tif_valid_request(read, blk, unit, count)) {
        error = read ? EINVAL : tif_deny();
    } else if (count) {
        if (buf_map(bp, &addr)) {
            error = EIO;
        } else {
            lck_mtx_lock(&tif_lock);
            int rc = tif_read_bytes(&tif_card, blk * unit, (uint8_t *)addr, &left);
            __atomic_fetch_add(&tif_ios, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&tif_reads, (uint32_t)(((uint64_t)(count - left) + 511) / 512),
                __ATOMIC_RELAXED);
            if (rc) {
                error = EIO;
                if (__atomic_fetch_add(&tif_errors, 1, __ATOMIC_RELAXED) < 4) {
                    printf("TIFFANY ROOT read rc=%d lba=%u int=%x\n", rc,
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
    case DKIOCGETPHYSICALBLOCKSIZE: *u = SDCC2_BLK; return 0;
    case DKIOCGETBLOCKCOUNT: *v = TIF_BYTES / unit; return 0;
    case DKIOCISWRITABLE: *u = 0; return 0;
    case DKIOCSYNCHRONIZE:
    case DKIOCSYNCHRONIZECACHE: return 0;
    case DKIOCGETMAXBLOCKCOUNTREAD: *v = 65536u / unit; return 0;
    case DKIOCGETMAXBLOCKCOUNTWRITE: *v = 0; return 0;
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

int
vince_emmc_rootdev(dev_t *dev)
{
    static struct sdcc2_ops ops;
    static uint8_t block[SDCC2_BLK];
    struct tiffany_sd_result v = {0};
    uint32_t enable = 0, rw = 1, test = 1, log = 1, rootrw = 1, hx = 0;

    if (__atomic_load_n(&tif_ready, __ATOMIC_ACQUIRE)) {
        *dev = tif_dev;
        return 0;
    }
    if (!PE_parse_boot_argn("tifsd", &enable, sizeof(enable)) || enable != 1 ||
        !PE_parse_boot_argn("tifhx", &hx, sizeof(hx)) || !hx ||
        !PE_parse_boot_argn("rootrw", &rootrw, sizeof(rootrw)) || rootrw ||
        !PE_parse_boot_argn("emmcrw", &rw, sizeof(rw)) || rw ||
        !PE_parse_boot_argn("emmcwritetest", &test, sizeof(test)) || test ||
        !PE_parse_boot_argn("vincelog", &log, sizeof(log)) || log)
        return EINVAL;

    printf("TIFFANY ROOT start SDCC2 PIO read-only\n");
    sd_core_va = ml_io_map(SDCC2_CORE_PA, 4096);
    sd_clock_va = ml_io_map(SDCC2_GCC_BCR, 4096);
    sd_pad_va = ml_io_map(SDCC2_PAD_PA, 4096);
    if (!sd_core_va || !sd_clock_va || !sd_pad_va)
        return ENOMEM;
    sdcc2_board_init(&tif_card, &ops, NULL, block);
    int rc = sdcc2_identify(&tif_card);
    if (!rc)
        rc = tif_sd_volume(&tif_card, &v);
    if (!rc && !tif_root_matches(&v, hx))
        rc = 28;
    printf("TIFFANY ROOT rc=%d len=%u HX=%x/%x\n", rc, v.sectors, v.primary, v.alternate);
    if (rc) {
        printf("TIFFANY ROOT cmd=%u int=%x\n", (unsigned)tif_card.err_cmd, tif_card.err_int);
        sdcc2_pad_restore(&tif_card);
        return EIO;
    }
    int bmaj = bdevsw_add(-1, &tif_bdevsw);
    if (bmaj < 0) {
        sdcc2_pad_restore(&tif_card);
        return ENXIO;
    }
    tif_dev = makedev(bmaj, 0);
    devfs_make_node(tif_dev, DEVFS_BLOCK, UID_ROOT, GID_OPERATOR, 0400, "sdroot0");
    __atomic_store_n(&tif_ready, 1, __ATOMIC_RELEASE);
    *dev = tif_dev;
    return 0;
}
#endif /* VINCE */
