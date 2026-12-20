#ifndef AEMU_HW_BOOT_ELF_H
#define AEMU_HW_BOOT_ELF_H

#include "exec/guest-elf.h"
#include "hw/core/boot-file.h"
#include "hw/core/machine.h"

bool boot_load_elf(BootLayout* layout, const char* path, uint64_t physical_mask,
                   GuestElfImage* image);

#endif
