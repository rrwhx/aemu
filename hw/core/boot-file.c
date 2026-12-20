#include "hw/core/boot-file.h"
#include "qemu/pread.h"
#include "hw/core/machine.h"

#include <errno.h>
#include <endian.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

BootFile boot_file_open(const char* path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return (BootFile){.fd = -1};
    }

    struct stat st;
    int error = 0;
    if (fstat(fd, &st) < 0) {
        error = errno;
    } else if (st.st_size < 0 || (uint64_t)st.st_size > SIZE_MAX) {
        error = EFBIG;
    }
    if (error) {
        close(fd);
        errno = error;
        return (BootFile){.fd = -1};
    }
    return (BootFile){.fd = fd, .size = st.st_size};
}

bool boot_file_load(BootFile file, void* dest) {
    bool loaded = !file.size || (dest && pread_full(file.fd, dest, file.size, 0));
    close(file.fd);
    return loaded;
}

bool boot_linux_image_open(const char* path, BootLinuxFormat format, BootLinuxImage* image) {
    static const struct {
        const char* arch;
        char magic[4];
    } formats[] = {
        [BOOT_LINUX_AARCH64] = {"AArch64", "ARM\x64"},
        [BOOT_LINUX_RISCV] = {"RISC-V", "RSC\x05"},
    };
    BootFile file = boot_file_open(path);
    if (file.fd < 0) {
        perror(path);
        return false;
    }
    uint64_t header[8];
    if (file.size < sizeof(header) || !pread_full(file.fd, header, sizeof(header), 0) ||
        memcmp((const char*)header + 56, formats[format].magic, 4)) {
        fprintf(stderr, "%s: invalid %s Linux Image header\n", path, formats[format].arch);
        close(file.fd);
        return false;
    }
    uint64_t size = le64toh(header[2]);
    *image = (BootLinuxImage){
        .file = file,
        .offset = le64toh(header[1]),
        .image_size = size,
        .span = file.size > size ? file.size : size,
        .flags = le64toh(header[3]),
    };
    return true;
}

static bool overlaps(BootRange a, BootRange b) {
    return a.start != a.end && b.start != b.end && a.start < b.end && b.start < a.end;
}

bool boot_layout_available(const BootLayout* layout, BootRange range) {
    if (range.start > range.end) {
        return false;
    }
    for (unsigned i = 0; i < layout->count; i++) {
        if (overlaps(range, layout->used[i])) {
            return false;
        }
    }
    return true;
}

bool boot_layout_reserve(BootLayout* layout, BootRange range) {
    if (layout->count == sizeof(layout->used) / sizeof(layout->used[0]) ||
        !boot_layout_available(layout, range)) {
        return false;
    }
    layout->used[layout->count++] = range;
    return true;
}

static bool place_in_range(const BootLayout* layout, BootRange free, uint64_t size, uint64_t align,
                           bool from_top, BootRange* result) {
    while (free.start <= free.end && size <= free.end - free.start) {
        uint64_t last = free.end - size;
        uint64_t start = from_top ? last & -align : free.start + (-free.start & (align - 1));
        if (start < free.start || start > last) {
            break;
        }
        BootRange candidate = {start, start + size};
        unsigned i;
        for (i = 0; i < layout->count; i++) {
            BootRange used = layout->used[i];
            if (overlaps(candidate, used)) {
                if (from_top) {
                    free.end = used.start;
                } else {
                    free.start = used.end;
                }
                break;
            }
        }
        if (i == layout->count) {
            *result = candidate;
            return true;
        }
    }
    return false;
}

bool boot_layout_place(BootLayout* layout, BootRange window, uint64_t size, uint64_t align,
                       bool from_top, BootRange* result) {
    if (!align || (align & (align - 1))) {
        return false;
    }
    const MachineState* machine = layout->machine;
    BootRange best = {0};
    bool found = false;
    for (unsigned i = 0; i < machine->address_space.region_count; i++) {
        const MemoryRegion* ram = &machine->address_space.regions[i];
        if (ram->kind != MEMORY_RAM) {
            continue;
        }
        uint64_t end = ram->base + ram->size;
        BootRange search = {
            window.start > ram->base ? window.start : ram->base,
            window.end < end ? window.end : end,
        };
        BootRange placed;
        if (place_in_range(layout, search, size, align, from_top, &placed) &&
            (!found || (from_top ? placed.start > best.start : placed.start < best.start))) {
            best = placed;
            found = true;
        }
    }
    if (!found || !boot_layout_reserve(layout, best)) {
        return false;
    }
    *result = best;
    return true;
}

bool boot_load_initrd(BootLayout* layout, const char* path, BootRange window, uint64_t align,
                      bool from_top, BootRange* image) {
    BootFile file = boot_file_open(path);
    if (file.fd < 0) {
        perror(path);
        return false;
    }
    if (!boot_layout_place(layout, window, file.size, align, from_top, image)) {
        close(file.fd);
        fprintf(stderr, "%s: initrd does not fit in guest RAM\n", path);
        return false;
    }
    if (!boot_file_load(file, machine_ram_ptr(layout->machine, image->start, file.size))) {
        fprintf(stderr, "%s: failed to read initrd\n", path);
        return false;
    }
    return true;
}
