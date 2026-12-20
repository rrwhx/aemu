#include "hw/core/boot-elf.h"
#include "exec/target.h"

static bool validate_segment(void* opaque, int fd, const GuestPhdr* ph, uint64_t addr) {
    const BootLayout* layout = opaque;
    if (!boot_layout_available(layout, (BootRange){addr, addr + ph->p_memsz})) {
        fputs("ELF segment overlaps boot data\n", stderr);
        return false;
    }
    return machine_ram_ptr(layout->machine, addr, ph->p_memsz) != NULL;
}

static bool load_segment(void* opaque, int fd, const GuestPhdr* ph, uint64_t addr) {
    return guest_elf_copy_segment(fd, ph, machine_ram_ptr(opaque, addr, ph->p_memsz));
}

bool boot_load_elf(BootLayout* layout, const char* path, uint64_t physical_mask,
                   GuestElfImage* image) {
    GuestElf elf;
    if (!guest_elf_open(&elf, path, interp_target.elf)) {
        return false;
    }
    if (elf.interp) {
        fprintf(stderr, "%s: dynamic ELF interpreter unsupported for system boot\n", path);
        guest_elf_close(&elf);
        return false;
    }
    GuestElfLoad load = {
        .physical_mask = physical_mask,
        .segment = validate_segment,
        .opaque = layout,
    };
    bool loaded = guest_elf_load_segments(&elf, &load, image);
    if (loaded) {
        if (layout->count == sizeof(layout->used) / sizeof(layout->used[0])) {
            fputs("no space to record the ELF boot image\n", stderr);
            loaded = false;
        } else {
            /* Keep later boot data out of gaps within the loaded image as well. */
            layout->used[layout->count++] = (BootRange){image->start, image->end};
            load.segment = load_segment;
            load.opaque = (void*)layout->machine;
            loaded = guest_elf_load_segments(&elf, &load, image);
        }
    }
    guest_elf_close(&elf);
    return loaded;
}
