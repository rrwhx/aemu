#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "exec/plugin.h"
#include "qemu/emu-frontend.h"
#include "qemu/emu-utils.h"
#include "exec/interp-runtime.h"
#include "exec-loop.h"
#include "exec/interp-control.h"
#include "linux-user/interp.h"
#include "monitor/monitor.h"
#ifndef CONFIG_USER_ONLY
#include "hw/char/console.h"
#include "hw/core/machine-boot.h"
#include "migration/checkpoint.h"
#endif

static const EmuLogItem log_items[] = {
    {CPU_LOG_HISTORY, "history", "keep the last 16 instruction PCs for info history"},
    {CPU_LOG_EXEC, "exec", "show the PC before each instruction"},
#ifdef CONFIG_USER_ONLY
    {LOG_STRACE, "strace", "log user-mode syscalls"},
#else
    {CPU_LOG_BOOT, "boot", "show boot inputs, configured devices and CPU entry"},
    {CPU_LOG_VIRTIO_BLK, "virtio_blk", "log VirtIO block requests and interrupts"},
    {CPU_LOG_GB100, "gb100", "log GB100 firmware, compute, transfers and faults"},
    {CPU_LOG_GB100_CMD, "gb100_cmd", "trace GB100 push methods and QMD dependencies"},
#endif
    {CPU_LOG_TB_CPU, "cpu", "show CPU registers before each instruction"},
    {CPU_LOG_TB_FPU, "fpu", "include FPU registers in the 'cpu' logging"},
    {CPU_LOG_INT, "int", "log interrupts and exceptions"},
    {LOG_UNIMP, "unimp", "log unsupported guest instructions"},
    {LOG_GUEST_ERROR, "guest_errors", "log invalid guest operations"},
#ifndef CONFIG_USER_ONLY
    {CPU_LOG_PAGE, "page", "log the initial PC and physical address map"},
    {CPU_LOG_TIMER, "timer", "log timer scheduling and idle wakeups"},
    {CPU_LOG_MMU, "mmu", "log MMU address translation"},
#ifdef TARGET_LOONGARCH64
    {CPU_LOG_PTW, "ptw", "log Page Table Walker"},
#endif
#endif
    {0, NULL, NULL},
};

#ifdef TARGET_LOONGARCH64
#ifndef CONFIG_USER_ONLY
static const EmuLogItem tlb_check_items[] = {
    {CPU_CHECK_TLB_MHIT, "tlb_mhit", "check for multiple TLB hits"},
    {0},
};
static unsigned tlb_checks;
#endif
#endif

static void interp_option(int opt, const char* arg) {
    switch (opt) {
    case 'd':
        if (!strcmp(arg, "help")) {
            puts("Log items for this build:");
            puts("  all          enable all logging items");
            for (const EmuLogItem* item = log_items; item->name; item++) {
                printf("  %-12s %s\n", item->name, item->help);
            }
            exit(EXIT_SUCCESS);
        }
        if (!strcmp(arg, "all")) {
            for (const EmuLogItem* item = log_items; item->name; item++) {
                qemu_loglevel |= item->mask;
            }
        } else {
            qemu_loglevel |= emu_log_mask(arg, log_items);
        }
        break;
#if defined(TARGET_LOONGARCH64) && !defined(CONFIG_USER_ONLY)
    case 'c':
        tlb_checks |= emu_log_mask(arg, tlb_check_items);
        break;
#endif
    default:
        abort();
    }
}

#ifndef CONFIG_USER_ONLY
void interp_dump_boot(CPUState* cpu, const EmuOptions* opts, FILE* out) {
    const MachineState* machine = interp_cpu_machine(cpu);
    fprintf(out, "boot machine=%s cpu=%s ram=%" PRIu64 " clock=%s",
            machine->mc->name, cpu->model_name, opts->ram_size,
            machine_uses_icount(machine) ? "icount" : "virtual");
    if (machine->icount.enabled) {
        fprintf(out, " shift=%u sleep=%s", machine->icount.shift, machine->icount.sleep ? "on" : "off");
    }
    fputc('\n', out);
    if (opts->restore) {
        fprintf(out, "boot restore=%s\n", opts->restore);
    } else {
        fprintf(out, "boot kernel=%s initrd=%s bios=%s\nboot append=%s\n",
                opts->kernel ?: "none", opts->initrd ?: "none", opts->bios ?: "none",
                boot_cmdline(opts));
    }
}
#endif

#ifdef CONFIG_USER_ONLY
static int interp_run_frontend(EmuOptions* opts, FILE* log, char** argv, char** envp)
#else
static int interp_run_frontend(MachineState* machine, EmuOptions* opts, FILE* log)
#endif
{
    logfile = log;
#ifdef CONFIG_USER_ONLY
    MachineState* machine = NULL;
#else
    if (qemu_loglevel_mask(CPU_LOG_VIRTIO_BLK)) {
        opts->devices.disk_trace = log;
    }
#endif
    CPUState* cpu = interp_cpu_create(machine);
    if (!cpu) {
        perror("CPU");
        return EXIT_FAILURE;
    }
    int status = EXIT_FAILURE;
#ifdef CONFIG_USER_ONLY
    int signal;
    cpu->runtime.user.icount = opts->icount;
#else
    machine->icount = opts->icount;
#endif

#if defined(TARGET_LOONGARCH64) && !defined(CONFIG_USER_ONLY)
    cpu_env(cpu)->hardware_ptw = opts->hardware_ptw;
    LOONGARCH_CPU(cpu)->tlb_checks = tlb_checks;
#endif
    const char* model = opts->cpu;
#ifndef CONFIG_USER_ONLY
    if (!model) {
        model = opts->restore_model;
    }
#endif
    if (!interp_cpu_configure(cpu, model)) {
        status = 2;
        goto cleanup;
    }

#ifdef CONFIG_USER_ONLY
    if (!linux_user_start(cpu, argv, envp, opts->interp_prefix)) {
        goto cleanup;
    }
#else
    if (!opts->restore) {
        emu_check_kernel_cmdline(strlen(boot_cmdline(opts)));
    }
    if (qemu_loglevel_mask(CPU_LOG_BOOT)) {
        interp_dump_boot(cpu, opts, log);
        emu_dump_devices(&opts->devices, log, DEVICE_CATEGORY_COUNT);
        fflush(log);
    }
    if (!board_map_ram(machine, opts->ram_size)) {
        perror("RAM");
        goto cleanup;
    }
    if (!board_realize(machine, opts)) {
        goto cleanup;
    }
    if (!machine_validate_address_space(machine)) {
        perror("physical address map");
        goto cleanup;
    }
    if (opts->restore) {
        if (!checkpoint_boot_restore(cpu, opts->restore, opts->cpu != NULL)) {
            goto cleanup;
        }
    } else {
        if (!machine_rtc_init(machine, opts->rtc)) {
            perror("RTC clock");
            goto cleanup;
        }
        machine_reset_devices(machine);
    }
    if (qemu_loglevel_mask(CPU_LOG_BOOT)) {
        fprintf(log, "boot ready pc=0x%" PRIx64 " timers=%u\n", interp_current_pc(cpu), machine->timer_count);
        fflush(log);
    }
    qemu_log_mask(CPU_LOG_TIMER, "timer clock=%s frequency=%u Hz sources=%u\n",
                  machine_uses_icount(machine) ? "icount" : "virtual",
                  machine->clock.frequency, machine->timer_count);
    if (qemu_loglevel_mask(CPU_LOG_PAGE)) {
        qemu_log("entry_addr:%" PRIx64 "\n", interp_current_pc(cpu));
        interp_dump_mtree(cpu, log);
    }
    console_input_init(true);
#endif

#ifdef CONFIG_PLUGIN
    if (opts->plugin && !interp_plugin_open(cpu, opts->plugin)) {
        goto cleanup;
    }
#endif
    exec_stats_start(&cpu->runtime.icount, &cpu->runtime.decode_stats);
    if (opts->monitor) {
        status = monitor_run(cpu, opts);
    } else {
        InterpStopReason stop = interp_run_until(cpu, UINT64_MAX, NULL, NULL);
        if (stop == INTERP_STOP_EXIT) {
            status = cpu->runtime.stop_detail & 255;
        } else {
            status = stop == INTERP_STOP_FAULT || stop == INTERP_STOP_EXCEPTION
                         ? EXIT_FAILURE
                         : EXIT_SUCCESS;
        }
    }
#ifdef CONFIG_PLUGIN
    interp_plugin_close(cpu);
#endif
#ifdef CONFIG_STAT
    interp_dump_counters(cpu, stderr);
#endif
    exec_stats_finish();

cleanup:
#ifdef CONFIG_USER_ONLY
    signal = cpu->runtime.stop == INTERP_STOP_SIGNAL ? cpu->runtime.stop_detail : 0;
    interp_cpu_destroy(cpu);
    if (signal) {
        fflush(log);
        linux_user_deliver_signal(signal);
    }
#endif
    return status;
}

const EmuFrontend emu_frontend = {
    .option = interp_option,
    .run = interp_run_frontend,
};
