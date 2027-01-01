/* Included after the pinned SDCC1 register and clock functions.
 * Only the VDIAG kernel thread calls this routine. Never register a disk. */
#include "tiffany_metadata.h"

#if !defined(TIFFANY) || !TIFFANY
#error "Tiffany only"
#endif

int
vince_emmc_rootdev(__unused dev_t *dev)
{
    return ENXIO;
}

void tiffany_ro_heartbeat(void);

void
tiffany_ro_heartbeat(void)
{
    static struct tiffany_card card;
    static uint32_t buffer[128];
    static int result = -1;
    static bool attempted;
    struct emmc *e = &ve.e;

    if (!attempted) {
        uint32_t enabled = 0, rw = 1, test = 1, log = 1;
        attempted = true;
        if (!PE_parse_boot_argn("tifro", &enabled, sizeof(enabled)) || enabled != 1 ||
            !PE_parse_boot_argn("emmcrw", &rw, sizeof(rw)) || rw ||
            !PE_parse_boot_argn("emmcwritetest", &test, sizeof(test)) || test ||
            !PE_parse_boot_argn("vincelog", &log, sizeof(log)) || log) {
            printf("TIFFANY RO disabled\n");
            return;
        }
        printf("TIFFANY RO start SDCC1 PIO\n");
        ve.core = ml_io_map(VE_CORE_PA, VE_MAP_SIZE);
        ve.gcc = ml_io_map(VE_GCC_PA, VE_MAP_SIZE);
        if (!ve.core || !ve.gcc) {
            result = 6;
        } else {
            e->ops = &ve_ops;
            e->priv = (void *)(ve.core + VE_HC_OFF);
            e->bounce = (uint8_t *)buffer;
            result = tiffany_probe_card(e, &card);
        }
    }
    if (result < 0) {
        return;
    }
    printf("TIFFANY RO rc=%d reads=%u sectors=%u slots=%u\n", result,
        card.completed_reads, card.sectors, card.entries);
    if (result) {
        printf("TIFFANY RO init=%s cmd=%u err=%s int=%x ack=%u\n",
            e->init_log, (unsigned)e->err_cmd, e->err_what ? e->err_what : "-",
            e->err_int, e->pwr_acks);
    }
}
#endif /* VINCE */
