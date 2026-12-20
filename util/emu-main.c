#include "qemu/emu-frontend.h"

#include <stdlib.h>

#ifndef CONFIG_USER_ONLY
#include "hw/core/machine.h"
#include "migration/checkpoint.h"
#include <signal.h>

static MachineState machine;

static void free_devices(DeviceConfig* devices, unsigned count) {
    for (unsigned i = 0; i < count; i++) {
        free(devices[i].path);
        if (devices[i].kind != DEVICE_VIRTIO_NET) {
            continue;
        }
        NetForward* rule = devices[i].net.forwards;
        while (rule) {
            NetForward* next = rule->next;
            free(rule);
            rule = next;
        }
    }
}

static void destroy_machine(void) {
    /* Fallback for an early exit from a running machine. */
    if (machine.cpu) {
        machine_destroy(&machine);
    }
}
#endif

int main(int argc, char** argv, char** envp) {
    EmuOptions opts = {0};
#ifndef CONFIG_USER_ONLY
    opts.ram_size = EMU_DEFAULT_RAM_SIZE;
    opts.monitor = true;
#endif
    argv = emu_parse_options(argv, &opts, emu_frontend.option);
#ifndef CONFIG_USER_ONLY
    if (opts.restore && !checkpoint_prepare_restore(&opts)) {
        return EXIT_FAILURE;
    }
#endif
    FILE* log = emu_open_log(opts.logfile);
#ifdef CONFIG_USER_ONLY
    return emu_frontend.run(&opts, log, argv, envp);
#else
    /* Let device backends handle EPIPE when a host socket disconnects. */
    signal(SIGPIPE, SIG_IGN);
    machine_init(&machine, MACHINE_MODE_SYSTEM);
    atexit(destroy_machine);
    int status = emu_frontend.run(&machine, &opts, log);
    if (!machine_destroy(&machine) && status == EXIT_SUCCESS) {
        status = EXIT_FAILURE;
    }
    free_devices(opts.devices.mmio, opts.devices.mmio_count);
    free_devices(opts.devices.pci, opts.devices.pci_count);
    return status;
#endif
}
