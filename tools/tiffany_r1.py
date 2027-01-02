"""R1 screen diagnostics on the fixed COW sources only."""
from phase1_sources import git
from prepare_tiffany import digest, require
from tiffany_emmc import PROBE, replace_once

INPUTS = {
    "bsd/kern/kern_exec.c": "495c2dacbddcc40df2b48c03e713a7fe638537b016a3e2246904dd730fbc072d",
    "bsd/kern/kern_exit.c": "437d1abeee805c8c1c7534335de0b6a25a4a820eead15c08d1f18856f6e6250e",
    "bsd/kern/kern_shutdown.c": "94c6f72af4b2d590818790288a05e8d7574e2bac2c58da2754cecf2e4874473b",
    "osfmk/arm64/sleh.c": "3cef8ec32106cc8902747051483e33fb387b152b0a6ce2adfd71e8d92b4108c3",
    "osfmk/arm64/vince_diag.c": "5165c681d34b6a99296463eb5968f208b59210a0be49671ef6f66a8a7466ebad",
}


def render(xnu):
    contents = {}
    for name, sha in INPUTS.items():
        require(digest(xnu / name) == sha, "R1 needs pinned COW input " + name)
        contents[name] = (xnu / name).read_text("utf-8")

    def change(path, before, after):
        contents[path] = replace_once(contents[path], before, after)

    decl = "extern void tiffany_r1_note(const char *, int, unsigned, unsigned);\n"
    anchor = "\t\tsweet_exec_sched(p, new_task);"
    change("bsd/kern/kern_exec.c", anchor, anchor + "\n\t\t" + decl +
           "\t\ttiffany_r1_note(p->p_name, proc_getpid(p), 0, 0);")
    anchor = "\tif (p->p_crash_behavior != 0 || p == initproc) {"
    change("bsd/kern/kern_exit.c", anchor, "\t" + decl +
           "\ttiffany_r1_note(p->p_comm, proc_getpid(p), 1, (unsigned)rv);\n" + anchor)

    shutdown = "bsd/kern/kern_shutdown.c"
    anchor = "\tint hostboot_option = 0;"
    change(shutdown, anchor, anchor + "\n\t" + decl + "\tproc_t tif_caller = current_proc();")
    for step, anchor in enumerate((
            "\tif ((howto & (RB_PANIC | RB_QUICK)) == (RB_PANIC | RB_QUICK)) {",
            "\tIOSystemShutdownNotification(howto, kIOSystemShutdownNotificationStageProcessExit);",
            "\t\tIOSystemShutdownNotification(howto, kIOSystemShutdownNotificationStageRootUnmount);",
            "\thost_reboot(host_priv_self(), hostboot_option);"), 2):
        change(shutdown, anchor,
               f"\ttiffany_r1_note(tif_caller->p_comm, proc_getpid(tif_caller), {step}, (unsigned)howto);\n" + anchor)

    irq = "\tvince_irq_stat[(intid == sweet_vtimer_intid) ? 0 : (intid < 16) ? 1 : 2]++;"
    change("osfmk/arm64/sleh.c", irq, irq + """
    if (intid == sweet_vtimer_intid && (unsigned)cdp->cpu_number < 8) {
        unsigned bit = 1u << cdp->cpu_number;
        if (!(__atomic_load_n(&vince_irq_stat[5], __ATOMIC_RELAXED) & bit)) {
            __atomic_fetch_or(&vince_irq_stat[5], bit, __ATOMIC_RELAXED);
        }
    }""")
    diag = "osfmk/arm64/vince_diag.c"
    anchor = "volatile uint32_t vince_irq_stat[8];"
    change(diag, anchor, anchor + "\n" + (PROBE / "tiffany_r1.inc").read_text("utf-8"))
    change(diag, "\ttiffany_p50_heartbeat();", "\ttiffany_p50_heartbeat();\n\ttiffany_r1_report();")
    # Retain the original dump for explicit debugging, not on normal R1 boots.
    change(diag, "\tvipc_init();",
           '\tunsigned int verbose = 0;\n\t(void)PE_parse_boot_argn("tifverbose", &verbose, sizeof(verbose));\n\tvipc_init();')
    change(diag, "if (dumped < sizeof(dump_at)", "if (verbose && dumped < sizeof(dump_at)")
    return contents


def install_trace(xnu):
    for path, text in render(xnu).items():
        (xnu / path).write_bytes(text.encode("utf-8"))
        print("Tiffany R1", path, digest(xnu / path))
    git(xnu, "add", "-f", "--", *INPUTS)
    print("Tiffany R1 tree", git(xnu, "write-tree").decode().strip(), flush=True)
