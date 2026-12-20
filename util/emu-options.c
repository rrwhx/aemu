#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "qemu/osdep.h"
#include "exec/plugin.h"
#include "qemu/emu-options.h"
#include <time.h>
#include "exec/target.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "qemu/emu-utils.h"

#ifndef CONFIG_USER_ONLY
#include "hw/core/machine-boot.h"
#endif

_Noreturn void emu_option_error(const char* fmt, ...) {
    va_list ap;
    fputs("aemu: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(2);
}

#ifndef CONFIG_DIFF
static const char* default_cpu_type(void) {
#ifdef CONFIG_USER_ONLY
    return interp_cpu_default_model(NULL);
#else
    return interp_cpu_default_model(&machine_class);
#endif
}

FILE* emu_open_log(const char* path) {
    if (!path) {
        return stderr;
    }
    FILE* log = fopen(path, "w");
    if (!log) {
        perror(path);
        exit(EXIT_FAILURE);
    }
    return log;
}

int emu_log_mask(const char* arg, const EmuLogItem* items) {
    int mask = 0;
    for (const char* start = arg;;) {
        size_t len = strcspn(start, ",");
        const EmuLogItem* item = items;
        while (item->mask && (strlen(item->name) != len || strncmp(start, item->name, len))) {
            item++;
        }
        if (!item->mask) {
            emu_option_error("unknown log mask '%.*s'", (int)len, start);
        }
        mask |= item->mask;
        if (!start[len]) {
            return mask;
        }
        start += len + 1;
    }
}

enum { OPT_BIOS = 256,
       OPT_APPEND_EXTRA,
       OPT_CPU,
       OPT_MONITOR,
       OPT_RESTORE,
       OPT_STRACE,
       OPT_DEVICE,
       OPT_ICOUNT,
       OPT_RTC };
enum { BOOT,
       DEVICES,
       EXECUTION,
       DIAGNOSTICS };

typedef struct EmuOptionSpec {
    unsigned group;
    int code; /* Character code for a short option. */
    const char *name, *value, *help;
    unsigned target;
} EmuOptionSpec;

static const EmuOptionSpec options[] = {
#ifndef CONFIG_USER_ONLY
    {BOOT, 'M', "-machine", "TYPE", "select the machine (-machine help lists types)"},
    {BOOT, 'k', "-kernel", "FILE", "boot a Linux kernel image"},
    {BOOT, 'i', "-initrd", "FILE", "load an initial ramdisk"},
    {BOOT, 'a', "-append", "TEXT", "replace the default kernel command line"},
    {BOOT, OPT_APPEND_EXTRA, "-append-extra", "TEXT", "add text after the default or -append (may include --)"},
    {BOOT, OPT_BIOS, "-bios", "FILE", "load OpenSBI fw_dynamic.bin with a separate Linux Image", TARGET_OPTION_BIOS},
    {BOOT, 'm', NULL, "[size=]SIZE[M|G]", NULL},
    {BOOT, OPT_RTC, "-rtc", "base=utc|DATE", "start at host UTC or YYYY-MM-DD[THH:MM:SS] UTC"},
    {BOOT, OPT_RESTORE, "-restore", "DIRECTORY", "restore a guest from a checkpoint"},
#endif
    {DEVICES, OPT_DEVICE, "-device", "MODEL[,PROP=VALUE,...]", "add an MMIO or PCI device (repeatable)"},
#ifdef CONFIG_USER_ONLY
    {EXECUTION, 'L', NULL, "DIR", "look up the guest ELF interpreter and libraries under DIR"},
#endif
    {EXECUTION, OPT_CPU, "-cpu", "MODEL[,PROP=VALUE,...]", "select a CPU (-cpu help lists models and features)"},
    {EXECUTION, OPT_ICOUNT, "-icount", "[shift=]N[,sleep=on|off]", "advance guest time by 2^N ns per instruction"},
#ifndef CONFIG_USER_ONLY
    {EXECUTION, 'w', NULL, NULL, "enable hardware page table walking", TARGET_OPTION_PTW},
#endif
    {DIAGNOSTICS, OPT_MONITOR, "-monitor", "stdio|none",
#ifdef CONFIG_USER_ONLY
     "stdio starts at the monitor. none runs the program directly (default)"},
#else
     "stdio shares serial and monitor input (default). none selects guest serial only"},
#endif
    {DIAGNOSTICS, 'd', NULL, "ITEM[,ITEM...]", "enable logging (-d help lists items for this build)"},
#ifdef CONFIG_USER_ONLY
    {DIAGNOSTICS, OPT_STRACE, "-strace", NULL, "trace guest system calls (same as -d strace)"},
#endif
    {DIAGNOSTICS, 'D', NULL, "FILE", "write logs to FILE (default stderr)"},
#ifndef CONFIG_USER_ONLY
    {DIAGNOSTICS, 'c', NULL, "tlb_mhit", "check for multiple TLB hits", TARGET_OPTION_PTW},
#endif
#ifdef CONFIG_PLUGIN
    {DIAGNOSTICS, 'p', "-plugin", "FILE[,ARG]", "load an instruction plugin"},
#endif
    {DIAGNOSTICS, 'h', "--help", NULL, "show this help"},
};

static bool option_available(const EmuOptionSpec* option) {
#ifdef CONFIG_USER_ONLY
    /* Reserve -device here too so it cannot be parsed as -d evice. */
    if (option->group == DEVICES) {
        return false;
    }
#endif
    if (option->code == OPT_CPU) {
        return interp_cpu_has_models();
    }
    return !option->target || (interp_target.options & option->target);
}

static void option_usage(const EmuOptionSpec* option) {
    char name[32], synopsis[144];
    if (option->code == 'h') {
        snprintf(name, sizeof(name), "-help, -h, --help");
    } else if (option->name && option->code < 256) {
        snprintf(name, sizeof(name), "%s, -%c", option->name, option->code);
    } else if (option->name) {
        snprintf(name, sizeof(name), "%s", option->name);
    } else {
        snprintf(name, sizeof(name), "-%c", option->code);
    }
    snprintf(synopsis, sizeof(synopsis), "%s%s%s", name,
             option->value ? " " : "", option->value ? option->value : "");
    printf("  %-29s%s", synopsis, strlen(synopsis) < 29 ? " " : "\n                                ");
#ifndef CONFIG_USER_ONLY
    if (option->code == 'm') {
        printf("RAM (default %u GiB, bare sizes in MiB)\n", (unsigned)(EMU_DEFAULT_RAM_SIZE / SZ_1G));
        return;
    }
#endif
    puts(option->help);
    if (option->code == OPT_ICOUNT) {
        printf("                                N is 0 to %d. Default clock follows host time.\n", ICOUNT_MAX_SHIFT);
#ifndef CONFIG_USER_ONLY
        puts("                                sleep=on (default) waits in real time when idle.");
        puts("                                sleep=off jumps to the next guest timer.");
#else
        puts("                                sleep only affects system emulation.");
#endif
    }
    if (option->code == OPT_CPU) {
        printf("                                Default CPU: %s. Use NAME=on|off or +/-NAME.\n",
               default_cpu_type());
    }

#ifndef CONFIG_USER_ONLY
    switch (option->code) {
    case 'M':
        printf("                                Default machine: %s\n", machine_class.name);
        break;
    case 'k':
        printf("                                Format: %s\n", machine_class.kernel_format);
        break;
    case OPT_RESTORE:
        puts("                                Restore RAM size, CPU and clock settings.");
        puts("                                -cpu must match the saved model and extensions.");
        puts("                                -icount can override shift or sleep on restore.");
        puts("                                Use a checkpoint saved without VirtIO devices, accelerators or PCIe.");
        break;
    case OPT_DEVICE:
        puts("                                -device help lists models and buses.");
        puts("                                -device MODEL,help lists properties.");
        break;
    case OPT_MONITOR:
        puts("                                Ctrl+A c switches between serial and monitor.");
        puts("                                Ctrl+A x exits. Ctrl+A h lists shortcuts.");
        break;
    }
#endif
}

static void usage(const char* prog) {
#ifdef CONFIG_USER_ONLY
    printf("Usage: %s [options] [--] program [args...]\n", prog);
    puts("Run a static or dynamically linked Linux ELF.");
#else
    printf("Usage: %s [options] (-kernel FILE | -restore DIRECTORY)\n", prog);
#endif
    static const char* const headings[] = {
        [BOOT] = "Boot and restore",
        [DEVICES] = "Devices",
        [EXECUTION] = "Execution",
        [DIAGNOSTICS] = "Diagnostics",
    };
    int group = -1;
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        if (!option_available(&options[i])) {
            continue;
        }
        if (group != (int)options[i].group) {
            group = options[i].group;
            printf("\n%s\n", headings[group]);
        }
        option_usage(&options[i]);
    }
    puts("\nLong options listed with one hyphen also accept two.");
    puts("Long options that take an argument also accept =VALUE.");
#ifndef CONFIG_USER_ONLY
    printf("\nDefault Linux command line (copy to customize)\n    -append '%s'\n",
           machine_class.default_cmdline);
    printf("\nExamples\n  %s %s -initrd initrd.cpio\n", prog, machine_class.boot_example);
    printf("  %s %s -initrd initrd.cpio \\\n"
           "    -device virtio-blk-pci,file=disk.raw,format=raw\n",
           prog, machine_class.boot_example);
#endif
}

#ifndef CONFIG_USER_ONLY
void emu_check_kernel_cmdline(size_t length) {
    if (length >= EMU_KERNEL_CMDLINE_SIZE) {
        emu_option_error("kernel command line too long");
    }
}

#endif

static const EmuOptionSpec* long_option(const char* token, const char* end) {
    bool double_dash = token[1] == '-';
    const char* name = token + (double_dash ? 2 : 1);
    size_t len = end - name;
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        const EmuOptionSpec* option = &options[i];
        if (!option->name) {
            continue;
        }
        bool double_only = option->name[1] == '-';
        const char* spelling = option->name + (double_only ? 2 : 1);
        if ((!double_only || double_dash || option->code == 'h') && strlen(spelling) == len && !strncmp(name, spelling, len)) {
            return option;
        }
    }
    return NULL;
}

static const EmuOptionSpec* short_option(char name) {
    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        if (options[i].code == name) {
            return &options[i];
        }
    }
    return NULL;
}

typedef struct OptionParser {
    const char* program;
    EmuOptions* opts;
    const char* append_extra;
    void (*frontend_option)(int, const char*);
} OptionParser;

/* Like QEMU, allow the first value to omit the shift= prefix. */
static IcountConfig parse_icount(const char* arg, bool* have_sleep) {
    IcountConfig cfg = {.sleep = true};
    for (const char* p = arg;;) {
        size_t len = strcspn(p, ",");
        if (!len) {
            emu_option_error("empty -icount parameter");
        }
        if (!strncmp(p, "sleep=", 6)) {
            if (*have_sleep) {
                emu_option_error("duplicate -icount sleep");
            }
            *have_sleep = true;
            if (len == 9 && !strncmp(p + 6, "off", 3)) {
                cfg.sleep = false;
            } else if (len != 8 || strncmp(p + 6, "on", 2)) {
                emu_option_error("-icount expects sleep=on or sleep=off");
            }
        } else {
            bool named = !strncmp(p, "shift=", 6);
            if (!named && (p != arg || memchr(p, '=', len))) {
                emu_option_error("unknown -icount parameter '%.*s'", (int)len, p);
            }
            if (cfg.enabled) {
                emu_option_error("duplicate -icount shift");
            }
            const char* number = named ? p + 6 : p;
            char* end;
            unsigned long shift = strtoul(number, &end, 10);
            if (*number < '0' || *number > '9' || end != p + len || shift > ICOUNT_MAX_SHIFT) {
                emu_option_error("-icount requires a numeric shift from 0 to %d", ICOUNT_MAX_SHIFT);
            }
            cfg.enabled = true;
            cfg.shift = shift;
        }
        if (!p[len]) {
            break;
        }
        p += len + 1;
    }
    return cfg;
}

#ifndef CONFIG_USER_ONLY
static RtcBase parse_rtc(const char* arg) {
    if (!strcmp(arg, "base=utc")) {
        return (RtcBase){.mode = RTC_BASE_UTC};
    }
    if (!strncmp(arg, "base=", 5)) {
        const char* value = arg + 5;
        const char* format = strlen(value) == 10 ? "%Y-%m-%d" : "%Y-%m-%dT%H:%M:%S";
        struct tm tm = {0};
        char check[24];
        const char* end = strptime(value, format, &tm);
        if (end && !*end) {
            time_t seconds = timegm(&tm);
            /* Round-trip to reject normalized dates such as February 30. */
            if (seconds >= 0 && (uint64_t)seconds <= UINT64_MAX / 1000000000 &&
                strftime(check, sizeof(check), format, &tm) && !strcmp(value, check)) {
                return (RtcBase){.mode = RTC_BASE_FIXED, .utc_ns = (uint64_t)seconds * 1000000000};
            }
        }
    }
    emu_option_error("-rtc expects base=utc or a UTC date base=YYYY-MM-DD[THH:MM:SS]");
}
#endif

static char** apply_option(OptionParser* parser, const EmuOptionSpec* option, char** args, char* arg) {
    EmuOptions* opts = parser->opts;
    char short_name[] = {'-', (char)option->code, '\0'};
    const char* name = option->name ? option->name : short_name;
    if (!option_available(option)) {
        emu_option_error("%s is unavailable for this target or build", name);
    }
    if (option->value && !arg) {
        arg = *++args;
        if (!arg) {
            emu_option_error("%s requires %s (see --help)", name, option->value);
        }
    } else if (!option->value && arg) {
        emu_option_error("%s takes no argument", name);
    }

    switch (option->code) {
    case 'h':
        usage(parser->program);
        exit(0);
    case 'D':
        opts->logfile = arg;
        break;
    case OPT_ICOUNT:
        if (opts->icount.enabled || opts->icount_sleep_set) {
            emu_option_error("duplicate -icount");
        }
        opts->icount = parse_icount(arg, &opts->icount_sleep_set);
        break;
    case OPT_MONITOR:
        if (!strcmp(arg, "help")) {
            puts("Available monitors:\n  stdio   interactive monitor on standard input\n"
                 "  none    disable the monitor");
            exit(0);
        }
        if (strcmp(arg, "stdio") && strcmp(arg, "none")) {
            emu_option_error("invalid monitor '%s' (expected stdio or none)", arg);
        }
        opts->monitor = !strcmp(arg, "stdio");
        break;
#ifdef CONFIG_PLUGIN
    case 'p':
        if (opts->plugin) {
            emu_option_error("only one plugin can be loaded");
        }
        if (!arg[0] || arg[0] == ',') {
            emu_option_error("missing plugin path");
        }
        opts->plugin = arg;
        break;
#endif
    case OPT_CPU:
        if (!strcmp(arg, "help")) {
            exit(interp_cpu_print_help(stdout, opts->icount.enabled, default_cpu_type()) ? 0 : 1);
        }
        opts->cpu = arg;
        break;
#ifdef CONFIG_USER_ONLY
    case OPT_STRACE:
        parser->frontend_option('d', "strace");
        break;
    case 'L':
        opts->interp_prefix = arg;
        break;
#else
    case 'M':
        if (!strcmp(arg, "help")) {
            printf("Supported machines are:\n%-16s %s (default)\n", machine_class.name, interp_target.name);
            exit(0);
        }
        if (strcmp(arg, machine_class.name)) {
            emu_option_error("unsupported machine '%s' (see -machine help)", arg);
        }
        break;
    case 'k':
        opts->kernel = arg;
        break;
    case 'i':
        opts->initrd = arg;
        break;
    case 'a':
        opts->append = arg;
        break;
    case OPT_APPEND_EXTRA:
        parser->append_extra = arg;
        break;
    case 'w':
        opts->hardware_ptw = true;
        break;
    case OPT_BIOS:
        opts->bios = arg;
        break;
    case OPT_RTC:
        if (opts->rtc.mode != RTC_BASE_DEFAULT) {
            emu_option_error("duplicate -rtc");
        }
        opts->rtc = parse_rtc(arg);
        break;
    case OPT_RESTORE:
        opts->restore = arg;
        break;
    case OPT_DEVICE:
        emu_device_option(&opts->devices, arg);
        break;
    case 'm':
        opts->ram_size = emu_size_bytes(strncmp(arg, "size=", 5) ? arg : arg + 5, "RAM");
        opts->ram_size_explicit = true;
        break;
#endif
    default:
        parser->frontend_option(option->code, arg);
        break;
    }
    return args;
}

char** emu_parse_options(char** argv, EmuOptions* opts, void (*frontend_option)(int, const char*)) {
    OptionParser parser = {
        .program = *argv,
        .opts = opts,
        .frontend_option = frontend_option,
    };
    char** args = argv + 1;
    for (; *args && (*args)[0] == '-' && (*args)[1]; args++) {
        char* token = *args;
        if (!strcmp(token, "--")) {
            args++;
            break;
        }
        char* equals = strchr(token, '=');
        const EmuOptionSpec* option = long_option(token, equals ? equals : token + strlen(token));
        if (option) {
            args = apply_option(&parser, option, args, equals ? equals + 1 : NULL);
            continue;
        }
        if (token[1] == '-') {
            emu_option_error("unrecognized option '%s' (see --help)", token);
        }
        for (char* short_name = token + 1; *short_name; short_name++) {
            option = short_option(*short_name);
            /* Keep unknown long options out of the log-mask parser. */
            if (!option || (short_name[1] && (*short_name == 'h' || *short_name == 'd'))) {
                emu_option_error("unrecognized option '%s' (see --help)", token);
            }
            char* value = option->value && short_name[1] ? short_name + 1 : NULL;
            args = apply_option(&parser, option, args, value);
            if (option->value) {
                break;
            }
        }
    }
#ifndef CONFIG_USER_ONLY
    if (!opts->restore && opts->icount_sleep_set && !opts->icount.enabled) {
        emu_option_error("-icount requires shift=N");
    }
    if (opts->kernel && opts->restore) {
        emu_option_error("choose -kernel FILE or -restore DIRECTORY");
    }
    if (opts->restore) {
        if (opts->rtc.mode != RTC_BASE_DEFAULT) {
            emu_option_error("-restore reads the RTC epoch from the checkpoint");
        }
        if (opts->append || parser.append_extra || opts->initrd) {
            emu_option_error("-append, -append-extra and -initrd require -kernel");
        }
        if (opts->hardware_ptw) {
            emu_option_error("-restore reads the page table walker configuration from the checkpoint. Use -w with -kernel");
        }
        if (opts->bios) {
            emu_option_error("-bios requires -kernel");
        }
        if (opts->devices.mmio_count || opts->devices.pci_count) {
            emu_option_error("checkpoint restore does not support VirtIO devices, accelerators or PCIe");
        }
    }
#endif
#ifdef CONFIG_USER_ONLY
    if (opts->icount_sleep_set && !opts->icount.enabled) {
        emu_option_error("-icount requires shift=N");
    }
    if (!*args) {
        emu_option_error("a guest program is required (see --help)");
    }
#else
    if (*args) {
        emu_option_error("unexpected argument '%s' (see --help)", *args);
    }
    if (!opts->kernel && !opts->restore) {
        emu_option_error("specify -kernel FILE or -restore DIRECTORY (see --help)");
    }
    /* Resolve -append first regardless of option order. Linux owns the
     * separator between kernel arguments and arguments for PID 1. */
    if (parser.append_extra && *parser.append_extra) {
        const char* base = boot_cmdline(opts);
        int len = snprintf(opts->combined_cmdline, sizeof(opts->combined_cmdline), "%s%s%s",
                           base, *base ? " " : "", parser.append_extra);
        emu_check_kernel_cmdline(len);
        opts->append = opts->combined_cmdline;
    }
#endif
    return args;
}
#endif
