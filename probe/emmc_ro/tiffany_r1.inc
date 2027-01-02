/* R1: a small, non-persistent record for the screen. No user buffers or paths.
 * Events 0/1 are spawn-policy completion and process exit. 2..5 are shutdown
 * milestones. Keep the initiating process across subsequent shutdown exits. */
static const char *const tif_jobs[] = {
    "other", "launchd", "mount", "mount_hfs", "seputil", "keybagd",
    "tzinit", "sysstatuscheck", "logd", "notifyd", "runningboardd",
    "backboardd", "SpringBoard"
};
static uint32_t tif_seen, tif_started, tif_exited, tif_last_failure;
static uint32_t tif_stop_by, tif_stop_stage;

void tiffany_r1_note(const char *, int, unsigned, unsigned);

void
tiffany_r1_note(const char *name, int pid, unsigned event, unsigned status)
{
    unsigned job = 0;
    for (unsigned i = 1; i < sizeof(tif_jobs) / sizeof(tif_jobs[0]); ++i) {
        if (strcmp(name, tif_jobs[i]) == 0) {
            job = i;
            break;
        }
    }
    if (event == 0) {
        __atomic_fetch_add(&tif_started, 1, __ATOMIC_RELAXED);
        __atomic_fetch_or(&tif_seen, 1u << job, __ATOMIC_RELAXED);
    } else if (event == 1) {
        unsigned n = __atomic_fetch_add(&tif_exited, 1, __ATOMIC_RELAXED);
        if (status != 0 && !__atomic_load_n(&tif_stop_by, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&tif_last_failure, (job << 16) | (status & 0xffff), __ATOMIC_RELAXED);
        }
        if (job || n < 12) {
            printf("R1 exit %s[%d] wait=0x%x\n", tif_jobs[job], pid, status);
        }
    } else {
        if (event == 2) {
            uint32_t empty = 0;
            uint32_t caller = ((uint32_t)pid << 8) | (job + 1);
            (void)__atomic_compare_exchange_n(&tif_stop_by, &empty, caller, false,
                __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&tif_stop_stage, event, __ATOMIC_RELAXED);
        printf("R1 stop step=%u caller=%s[%d] flags=0x%x\n", event, tif_jobs[job], pid, status);
    }
}

static void
tiffany_r1_report(void)
{
    uint32_t failure = __atomic_load_n(&tif_last_failure, __ATOMIC_RELAXED);
    uint32_t caller = __atomic_load_n(&tif_stop_by, __ATOMIC_ACQUIRE);
    printf("R1 timerCPU=0x%x jobs=0x%x spawn=%u exit=%u fail=%s/0x%x\n",
        __atomic_load_n(&vince_irq_stat[5], __ATOMIC_RELAXED),
        __atomic_load_n(&tif_seen, __ATOMIC_RELAXED),
        __atomic_load_n(&tif_started, __ATOMIC_RELAXED),
        __atomic_load_n(&tif_exited, __ATOMIC_RELAXED),
        failure ? tif_jobs[failure >> 16] : "-", failure & 0xffff);
    if (caller) {
        printf("R1 shutdown by %s[%u] stage=%u\n", tif_jobs[(caller & 255) - 1],
            caller >> 8, __atomic_load_n(&tif_stop_stage, __ATOMIC_RELAXED));
    }
}
