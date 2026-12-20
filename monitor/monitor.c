#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "monitor.h"
#include "qemu/emu-options.h"
#include "exec/target.h"
#include "migration/checkpoint.h"
#include "hw/char/console.h"
#include "hw/core/clock.h"
#include "qemu/bswap.h"
#include "qemu/units.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct Monitor {
    CPUState* cpu;
    const EmuOptions* opts;
    uint64_t budget;
    uint64_t run_ns, retired;
    uint64_t resume_pc, resume_icount;
    bool skip_breakpoint;
    struct {
        uint64_t pc;
        bool enabled;
    } points[4];
} Monitor;

typedef enum MonitorAction {
    MONITOR_PROMPT,
    MONITOR_RESUME,
    MONITOR_QUIT,
    MONITOR_USAGE,
} MonitorAction;

typedef struct MonitorCommand {
    const char *name, *alias, *usage;
    MonitorAction (*run)(Monitor*, char*);
} MonitorCommand;

#ifdef CONFIG_USER_ONLY
static volatile sig_atomic_t interrupt_pending;

static void monitor_interrupt(int signal) {
    interrupt_pending = 1;
}
#endif

static const char* skip_space(const char* text) {
    while (isspace((unsigned char)*text)) {
        text++;
    }
    return text;
}

static bool parse_number(const char** text, int base, uint64_t* value) {
    const char* start = skip_space(*text);
    char* end;

    if (!isdigit((unsigned char)*start)) {
        return false;
    }
    errno = 0;
    uint64_t result = strtoull(start, &end, base);
    if (errno == ERANGE || end == start) {
        return false;
    }
    *text = end;
    *value = result;
    return true;
}

static int monitor_breakpoint(const Monitor* monitor, uint64_t pc) {
    for (unsigned i = 0; i < sizeof(monitor->points) / sizeof(monitor->points[0]); i++) {
        if (monitor->points[i].enabled && monitor->points[i].pc == pc) {
            return i;
        }
    }
    return -1;
}

static InterpStopReason monitor_check(CPUState* cpu, void* opaque) {
    const Monitor* monitor = opaque;
#ifdef CONFIG_USER_ONLY
    if (interrupt_pending) {
        return INTERP_STOP_REQUEST;
    }
#endif
    uint64_t pc = interp_cpu_pc(cpu);
    if (monitor->skip_breakpoint && pc == monitor->resume_pc &&
        interp_cpu_icount(cpu) == monitor->resume_icount) {
        return INTERP_CONTINUE;
    }
    return monitor_breakpoint(monitor, pc) >= 0 ? INTERP_STOP_BREAKPOINT : INTERP_CONTINUE;
}

static InterpStopCheck monitor_stop_check(const Monitor* monitor) {
#ifdef CONFIG_USER_ONLY
    return monitor_check;
#else
    for (unsigned i = 0; i < sizeof(monitor->points) / sizeof(monitor->points[0]); i++) {
        if (monitor->points[i].enabled) {
            return monitor_check;
        }
    }
    return NULL;
#endif
}

static MonitorAction monitor_cont(Monitor* monitor, char* args) {
    if (*args) {
        return MONITOR_USAGE;
    }
    monitor->budget = UINT64_MAX;
    return MONITOR_RESUME;
}

static MonitorAction monitor_quit(Monitor* monitor, char* args) {
    return *args ? MONITOR_USAGE : MONITOR_QUIT;
}

static MonitorAction monitor_step(Monitor* monitor, char* args) {
    uint64_t count = 1;
    const char* text = args;
    if (*text && (!parse_number(&text, 0, &count) || *skip_space(text) ||
                  !count || count == UINT64_MAX)) {
        return MONITOR_USAGE;
    }
    monitor->budget = count;
    return MONITOR_RESUME;
}

static MonitorAction monitor_break(Monitor* monitor, char* args) {
    const char* text = args;
    uint64_t address;
    if (!parse_number(&text, 0, &address) || *skip_space(text)) {
        return MONITOR_USAGE;
    }
    if (monitor_breakpoint(monitor, address) >= 0) {
        fprintf(stderr, "Breakpoint already set at 0x%" PRIx64 "\n", address);
        return MONITOR_PROMPT;
    }
    for (unsigned i = 0; i < sizeof(monitor->points) / sizeof(monitor->points[0]); i++) {
        if (!monitor->points[i].enabled) {
            monitor->points[i].pc = address;
            monitor->points[i].enabled = true;
            fprintf(stderr, "Breakpoint %u at 0x%" PRIx64 "\n", i, address);
            return MONITOR_PROMPT;
        }
    }
    fputs("No free breakpoint slots\n", stderr);
    return MONITOR_PROMPT;
}

static MonitorAction monitor_delete(Monitor* monitor, char* args) {
    if (!*args) {
        memset(monitor->points, 0, sizeof(monitor->points));
        return MONITOR_PROMPT;
    }
    const char* text = args;
    uint64_t index;
    if (!parse_number(&text, 0, &index) || *skip_space(text) ||
        index >= sizeof(monitor->points) / sizeof(monitor->points[0])) {
        return MONITOR_USAGE;
    }
    monitor->points[index].enabled = false;
    return MONITOR_PROMPT;
}

static MonitorAction monitor_help(Monitor* monitor, char* args);

static MonitorAction monitor_set(Monitor* monitor, char* args) {
    char* name = args + (*args == '$');
    char* end = name + strcspn(name, " \t=");
    const char* text = skip_space(end);
    if (end == name || *text != '=') {
        return MONITOR_USAGE;
    }
    text = skip_space(text + 1);
    *end = 0;
    AemuRegInfo info;
    if (!interp_lookup_reg(monitor->cpu, name, &info)) {
        fprintf(stderr, "Unknown register '%s'\n", name);
        return MONITOR_PROMPT;
    }
    if (!info.writable) {
        fprintf(stderr, "Register '%s' is read-only\n", name);
        return MONITOR_PROMPT;
    }
    if (strncasecmp(text, "0x", 2)) {
        return MONITOR_USAGE;
    }
    text += 2;
    size_t digits = strspn(text, "0123456789abcdefABCDEF");
    if (!digits || text[digits] || digits > 2 * info.size) {
        return MONITOR_USAGE;
    }
    uint8_t* bytes = calloc(info.size, 1);
    if (!bytes) {
        perror("register value");
        return MONITOR_PROMPT;
    }
    for (size_t i = 0; i < digits; i++) {
        int c = tolower((unsigned char)text[digits - i - 1]);
        unsigned digit = c >= 'a' ? c - 'a' + 10 : c - '0';
        bytes[i / 2] |= digit << (4 * (i % 2));
    }
    if (!interp_write_register(monitor->cpu, name, bytes, info.size)) {
        fprintf(stderr, "Could not write register '%s'\n", name);
    }
    free(bytes);
    return MONITOR_PROMPT;
}

static MonitorAction monitor_info(Monitor* monitor, char* args) {
    if (!*args || !strcmp(args, "help")) {
        return monitor_help(monitor, "info");
    }
    if (!strcmp(args, "registers") || !strcmp(args, "r") || !strcmp(args, "gpr")) {
        interp_dump_registers(monitor->cpu, stderr);
    } else if (!strncmp(args, "registers ", 10)) {
        const char* name = skip_space(args + 10);
        name += *name == '$';
        if (!interp_dump_register(monitor->cpu, stderr, name)) {
            fprintf(stderr, "Unknown register '%s'\n", name);
        }
    } else if (!strcmp(args, "vector")) {
        interp_dump_vectors(monitor->cpu, stderr, NULL);
    } else if (!strcmp(args, "fpr")) {
        interp_dump_fpu(monitor->cpu, stderr);
    } else if (!strcmp(args, "cpu") || !strcmp(args, "cpus")) {
        interp_dump_cpu(monitor->cpu, stderr);
    } else if (!strcmp(args, "history")) {
        interp_dump_history(monitor->cpu, stderr);
    } else if (!strcmp(args, "stats")) {
        interp_dump_stats(monitor->cpu, stderr, monitor->retired, monitor->run_ns);
#ifndef CONFIG_USER_ONLY
    } else if (!strcmp(args, "boot")) {
        interp_dump_boot(monitor->cpu, monitor->opts, stderr);
    } else if (!strcmp(args, "block")) {
        emu_dump_devices(&monitor->opts->devices, stderr, DEVICE_STORAGE);
    } else if (!strcmp(args, "network")) {
        emu_dump_devices(&monitor->opts->devices, stderr, DEVICE_NETWORK);
    } else if (!strcmp(args, "mtree") || !strcmp(args, "mtree -f")) {
        interp_dump_mtree(monitor->cpu, stderr);
    } else if (!strcmp(args, "qtree") || !strcmp(args, "qtree -b")) {
        interp_dump_qtree(monitor->cpu, stderr, !strcmp(args, "qtree -b"));
    } else if (!strcmp(args, "pci")) {
        interp_dump_bus(monitor->cpu, stderr, "pci");
    } else if (!strcmp(args, "irq")) {
        interp_dump_irqs(monitor->cpu, stderr);
    } else if (!strcmp(args, "timers")) {
        interp_dump_timers(monitor->cpu, stderr);
#endif
    } else if (!strcmp(args, "csr")) {
        interp_dump_csrs(monitor->cpu, stderr);
#if !defined(CONFIG_USER_ONLY) || defined(TARGET_LOONGARCH64)
    } else if (!strcmp(args, "tlb")) {
        interp_dump_tlb(monitor->cpu, stderr);
#endif
#ifdef TARGET_LOONGARCH64
    } else if (!strcmp(args, "lsx")) {
        interp_dump_vectors(monitor->cpu, stderr, "vr");
#endif
    } else if (!strcmp(args, "status")) {
        fprintf(stderr, "paused pc=0x%" PRIx64 " instructions=%" PRIu64 "\n",
                interp_cpu_pc(monitor->cpu), interp_cpu_icount(monitor->cpu));
    } else if (!strcmp(args, "breakpoints") || !strcmp(args, "b")) {
        for (unsigned i = 0; i < sizeof(monitor->points) / sizeof(monitor->points[0]); i++) {
            if (monitor->points[i].enabled) {
                fprintf(stderr, "%u 0x%" PRIx64 "\n", i, monitor->points[i].pc);
            }
        }
    } else {
        return MONITOR_USAGE;
    }
    return MONITOR_PROMPT;
}

static void monitor_print_value(uint64_t value, unsigned width, char format) {
    switch (format) {
    case 'x':
        fprintf(stderr, "0x%0*" PRIx64, (int)width * 2, value);
        break;
    case 'o':
        fprintf(stderr, "0%" PRIo64, value);
        break;
    case 'd': {
        unsigned shift = 64 - width * 8;
        fprintf(stderr, "%" PRId64, (int64_t)(value << shift) >> shift);
        break;
    }
    case 'u':
        fprintf(stderr, "%" PRIu64, value);
        break;
    case 'c':
        fprintf(stderr, "'%c'", value <= 127 && isprint((unsigned char)value) ? (int)value : '.');
        break;
    }
}

static MonitorAction monitor_dump(Monitor* monitor, const char* args, bool physical) {
    unsigned width = 4;
    uint64_t count = 1, address;
    char format = 'x';
    if (*args == '/') {
        args++;
        if (isdigit((unsigned char)*args) && !parse_number(&args, 10, &count)) {
            return MONITOR_USAGE;
        }
        while (*args && !isspace((unsigned char)*args)) {
            switch (*args) {
            case 'b':
                width = 1;
                break;
            case 'h':
                width = 2;
                break;
            case 'w':
                width = 4;
                break;
            case 'g':
                width = 8;
                break;
            case 'x':
            case 'd':
            case 'u':
            case 'o':
            case 'c':
                format = *args;
                break;
            default:
                return MONITOR_USAGE;
            }
            args++;
        }
    }
    if (!count || !parse_number(&args, 0, &address) || *skip_space(args) ||
        width - 1 > UINT64_MAX - address ||
        count - 1 > (UINT64_MAX - address - (width - 1)) / width) {
        return MONITOR_USAGE;
    }
    for (uint64_t i = 0; i < count; i++, address += width) {
        uint8_t data[8];
        bool ok = physical ? interp_read_ram(monitor->cpu, address, data, width)
                           : interp_read_virtual(monitor->cpu, address, data, width);
        if (!ok) {
            fprintf(stderr, "Cannot read %s address 0x%" PRIx64 "\n",
                    physical ? "physical" : "virtual", address);
            break;
        }
        fprintf(stderr, "0x%016" PRIx64 "  ", address);
        monitor_print_value(ldn_le_p(data, width), width, format);
        fputc('\n', stderr);
    }
    return MONITOR_PROMPT;
}

static MonitorAction monitor_x(Monitor* monitor, char* args) {
    return monitor_dump(monitor, args, false);
}

static MonitorAction monitor_xp(Monitor* monitor, char* args) {
    return monitor_dump(monitor, args, true);
}

#ifndef CONFIG_USER_ONLY
static MonitorAction monitor_checkpoint(Monitor* monitor, char* args) {
    if (!*args) {
        return MONITOR_USAGE;
    }
    int status = save_checkpoint(monitor->cpu, args);
    if (status == -ENOTSUP) {
        fputs("checkpoint does not support VirtIO devices, accelerators or PCIe\n", stderr);
    } else if (status) {
        fprintf(stderr, "cannot save checkpoint %s: %s\n", args, strerror(-status));
    } else {
        fprintf(stderr, "checkpoint saved at instruction %" PRIu64 "\n", interp_cpu_icount(monitor->cpu));
    }
    return MONITOR_PROMPT;
}
#endif

static const MonitorCommand commands[] = {
    {"help", "h", "help [command]", monitor_help},
    {"cont", "c", "cont", monitor_cont},
    {"quit", "q", "quit", monitor_quit},
    {"info", "i", "info registers [name]|status|breakpoints|fpr|vector|csr|cpu|cpus|stats|history"
#ifndef CONFIG_USER_ONLY
                  "|boot|block|network|mtree [-f]|qtree [-b]|pci|irq|timers|tlb"
#elif defined(TARGET_LOONGARCH64)
                  "|tlb"
#endif
#ifdef TARGET_LOONGARCH64
                  "|lsx"
#endif
     ,
     monitor_info},
    {"set", NULL, "set $register = 0xvalue", monitor_set},
    {"x", NULL, "x /fmt addr", monitor_x},
    {"xp", NULL, "xp /fmt addr", monitor_xp},
    {"si", "s", "si [count]", monitor_step},
    {"break", "b", "break addr", monitor_break},
    {"delete", "d", "delete [breakpoint]", monitor_delete},
#ifndef CONFIG_USER_ONLY
    {"ckpt", "p", "ckpt name", monitor_checkpoint},
#endif
};

static MonitorAction monitor_help(Monitor* monitor, char* args) {
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        const MonitorCommand* cmd = &commands[i];
        if (!*args || !strcmp(args, cmd->name) || (cmd->alias && !strcmp(args, cmd->alias))) {
            fprintf(stderr, "%s\n", cmd->usage);
            if (*args) {
                return MONITOR_PROMPT;
            }
        }
    }
    if (*args) {
        return MONITOR_USAGE;
    }
    return MONITOR_PROMPT;
}

static MonitorAction monitor_command(Monitor* monitor, char* line) {
    char* name = (char*)skip_space(line);
    size_t len = strcspn(name, " \t\r\n/");
    if (!len) {
        return MONITOR_PROMPT;
    }
    char* args = (char*)skip_space(name + len);
    size_t arg_len = strlen(args);
    while (arg_len && isspace((unsigned char)args[arg_len - 1])) {
        args[--arg_len] = '\0';
    }
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
        const MonitorCommand* cmd = &commands[i];
        if ((strlen(cmd->name) == len && !strncmp(cmd->name, name, len)) ||
            (cmd->alias && strlen(cmd->alias) == len && !strncmp(cmd->alias, name, len))) {
            MonitorAction action = cmd->run(monitor, args);
            if (action == MONITOR_USAGE) {
                fprintf(stderr, "Usage: %s\n", cmd->usage);
                return MONITOR_PROMPT;
            }
            return action;
        }
    }
    fprintf(stderr, "Unknown command '%.*s'\n", (int)len, name);
    return MONITOR_PROMPT;
}

static const char monitor_prompt_text[] = "(aemu) ";

#ifndef CONFIG_USER_ONLY
static MonitorAction monitor_terminal_line(Monitor* monitor) {
    char line[1024];
    size_t len = 0;
    bool overflow = false;
    bool echo = isatty(STDIN_FILENO) && isatty(STDERR_FILENO);

    for (;;) {
        int key = console_monitor_read();
        switch (key) {
        case CONSOLE_MONITOR_EOF:
        case CONSOLE_MONITOR_QUIT:
            fputc('\n', stderr);
            return MONITOR_QUIT;
        case CONSOLE_MONITOR_SWITCH:
            fputc('\n', stderr);
            return monitor_cont(monitor, "");
        case CONSOLE_MONITOR_HELP:
            console_monitor_help();
            if (echo) {
                fputs(monitor_prompt_text, stderr);
                fwrite(line, 1, len, stderr);
                fflush(stderr);
            }
            break;
        case '\r':
        case '\n':
            if (echo) {
                fputc('\n', stderr);
            }
            if (overflow) {
                fputs("Monitor command too long\n", stderr);
                return MONITOR_PROMPT;
            }
            line[len] = '\0';
            return monitor_command(monitor, line);
        case 0x03:
            fputc('\n', stderr);
            return MONITOR_PROMPT;
        case '\b':
        case 0x7f:
            if (len) {
                len--;
                if (echo) {
                    fputs("\b \b", stderr);
                }
            }
            break;
        default:
            if (key < ' ' && key != '\t') {
                break;
            }
            if (len + 1 < sizeof(line)) {
                line[len++] = key;
                if (echo) {
                    fputc(key, stderr);
                }
            } else {
                overflow = true;
            }
            break;
        }
    }
}
#endif

static MonitorAction monitor_prompt(Monitor* monitor) {
    MonitorAction action;
    do {
        fputs(monitor_prompt_text, stderr);
        fflush(stderr);
#ifdef CONFIG_USER_ONLY
        char* line = NULL;
        size_t capacity = 0;
        if (getline(&line, &capacity, stdin) >= 0) {
            action = monitor_command(monitor, line);
        } else if (errno == EINTR) {
            interrupt_pending = 0;
            clearerr(stdin);
            fputc('\n', stderr);
            action = MONITOR_PROMPT;
        } else {
            action = MONITOR_QUIT;
        }
        free(line);
#else
        action = monitor_terminal_line(monitor);
#endif
    } while (action == MONITOR_PROMPT);
    return action;
}

int monitor_run(CPUState* cpu, const struct EmuOptions* opts) {
    Monitor monitor = {.cpu = cpu, .opts = opts, .budget = UINT64_MAX};
    int status = 0;
#ifdef CONFIG_USER_ONLY
    struct sigaction previous;
    struct sigaction action = {.sa_handler = monitor_interrupt};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, &previous) != 0) {
        perror("monitor SIGINT");
        return EXIT_FAILURE;
    }
    /* Leave bytes after the command available to the guest's next read. */
    setvbuf(stdin, NULL, _IONBF, 0);
    MonitorAction next = monitor_prompt(&monitor);
#else
    console_enable_monitor();
    MonitorAction next = MONITOR_RESUME;
#endif
    while (next == MONITOR_RESUME) {
        monitor.resume_pc = interp_cpu_pc(cpu);
        monitor.resume_icount = interp_cpu_icount(cpu);
        uint64_t start = host_monotonic_ns();
        InterpRunResult result = interp_run(cpu, monitor.budget, monitor_stop_check(&monitor), &monitor);
        monitor.run_ns += host_monotonic_ns() - start;
        monitor.retired += result.instructions;
        monitor.skip_breakpoint = result.stop == INTERP_STOP_BREAKPOINT;
        if (result.stop == INTERP_STOP_EXIT) {
            status = result.detail & 255;
            break;
        }
        if (result.stop == INTERP_STOP_SIGNAL) {
            break;
        }
        if (result.stop == INTERP_STOP_FAULT) {
            status = EXIT_FAILURE;
        }
        switch (result.stop) {
        case INTERP_STOP_REQUEST:
#ifdef CONFIG_USER_ONLY
            interrupt_pending = 0;
#else
            if (console_monitor_take_request() == CONSOLE_MONITOR_QUIT) {
                next = MONITOR_QUIT;
                continue;
            }
#endif
            fputc('\n', stderr);
            break;
        case INTERP_STOP_BREAKPOINT:
            fprintf(stderr, "\nBreakpoint %d at 0x%" PRIx64 "\n",
                    monitor_breakpoint(&monitor, result.pc), result.pc);
            break;
        case INTERP_STOP_BUDGET:
            fprintf(stderr, "pc=0x%" PRIx64 "\n", result.pc);
            break;
        default:
            fprintf(stderr, "Stopped at 0x%" PRIx64 " (reason %d, detail 0x%" PRIx64 ")\n",
                    result.pc, result.stop, result.detail);
            break;
        }
        next = monitor_prompt(&monitor);
    }
#ifdef CONFIG_USER_ONLY
    sigaction(SIGINT, &previous, NULL);
#endif
    return status;
}
