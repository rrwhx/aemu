#ifndef AEMU_OPTIONS_H
#define AEMU_OPTIONS_H

#include "hw/core/clock.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "qemu/option-parser.h"

#ifndef CONFIG_USER_ONLY
#include "qemu/units.h"
#include "hw/core/platform.h"
#define EMU_DEFAULT_RAM_SIZE SZ_4G
enum { EMU_KERNEL_CMDLINE_SIZE = 4096 };
#endif

typedef struct EmuOptions {
    char *kernel, *initrd, *append, *logfile;
    const char* cpu;
    const char* plugin;
    IcountConfig icount;
    bool icount_sleep_set;
    bool monitor;
#ifdef CONFIG_USER_ONLY
    const char* interp_prefix;
#else
    DeviceOptions devices;
    RtcBase rtc;
    uint64_t ram_size;
    char combined_cmdline[EMU_KERNEL_CMDLINE_SIZE];
    const char *bios, *restore;
    const char* restore_model; /* Canonical name from the checkpoint header. */
    bool ram_size_explicit;
    bool hardware_ptw;
#endif
} EmuOptions;

typedef struct EmuLogItem {
    int mask;
    const char *name, *help;
} EmuLogItem;

/* Consume emulator options and return the remaining guest arguments. */
char** emu_parse_options(char** argv, EmuOptions* opts, void (*frontend_option)(int, const char*));
FILE* emu_open_log(const char* path);
int emu_log_mask(const char* arg, const EmuLogItem* items);
#ifndef CONFIG_USER_ONLY
void emu_check_kernel_cmdline(size_t length);
void emu_dump_devices(const DeviceOptions* opts, FILE* out, DeviceCategory category);
#endif

#endif
