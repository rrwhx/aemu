#ifndef AEMU_BOOT_FILE_H
#define AEMU_BOOT_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct MachineState;

typedef struct BootFile {
    int fd;
    size_t size;
} BootFile;

/* A failed open returns a negative descriptor and sets errno. */
BootFile boot_file_open(const char* path);
/* The caller checks the destination range. Loading consumes the descriptor. */
bool boot_file_load(BootFile file, void* dest);

typedef struct BootLinuxImage {
    BootFile file;
    uint64_t offset, image_size, span, flags;
} BootLinuxImage;

typedef enum BootLinuxFormat {
    BOOT_LINUX_AARCH64,
    BOOT_LINUX_RISCV,
} BootLinuxFormat;

bool boot_linux_image_open(const char* path, BootLinuxFormat format, BootLinuxImage* image);

typedef struct BootRange {
    uint64_t start, end;
} BootRange;

typedef struct BootLayout {
    const struct MachineState* machine;
    BootRange used[8];
    unsigned count;
} BootLayout;

/* Record occupied physical ranges and allocate aligned space in usable RAM. */
bool boot_layout_available(const BootLayout* layout, BootRange range);
bool boot_layout_reserve(BootLayout* layout, BootRange range);
bool boot_layout_place(BootLayout* layout, BootRange window, uint64_t size, uint64_t align,
                       bool from_top, BootRange* result);
bool boot_load_initrd(BootLayout* layout, const char* path, BootRange window, uint64_t align,
                      bool from_top, BootRange* image);

#endif
