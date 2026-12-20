#ifndef AEMU_GUEST_ELF_H
#define AEMU_GUEST_ELF_H

#include <elf.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct GuestElfFormat {
    uint16_t machine;
    uint8_t elf_class;
} GuestElfFormat;

typedef struct GuestEhdr {
    uint64_t e_entry, e_phoff;
    uint16_t e_type, e_phnum, e_phentsize;
} GuestEhdr;

typedef struct GuestPhdr {
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
    uint32_t p_type, p_flags;
} GuestPhdr;

typedef struct GuestElf {
    int fd;
    const char* path;
    GuestEhdr header;
    GuestPhdr* phdrs;
    const GuestPhdr* interp;
} GuestElf;

typedef struct GuestElfImage {
    uint64_t entry, start, end, phdr, bias, align;
    unsigned phnum, phent;
    bool executable_entry;
} GuestElfImage;

typedef struct GuestElfLoad {
    /* Zero uses p_vaddr. Physical loaders supply their board's p_paddr mask. */
    uint64_t physical_mask;
    uint64_t bias;
    bool (*segment)(void* opaque, int fd, const GuestPhdr* ph, uint64_t addr);
    void* opaque;
} GuestElfLoad;

bool guest_elf_open(GuestElf* elf, const char* path, GuestElfFormat format);
void guest_elf_close(GuestElf* elf);
/* With no segment callback this computes the layout without writing memory. */
bool guest_elf_load_segments(const GuestElf* elf, const GuestElfLoad* load,
                             GuestElfImage* image);
bool guest_elf_copy_segment(int fd, const GuestPhdr* ph, void* dest);

#endif
