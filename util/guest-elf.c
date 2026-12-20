#include "exec/guest-elf.h"
#include "qemu/pread.h"
#include "qemu/anon-memory.h"
#include <endian.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void guest_elf_close(GuestElf* elf) {
    close(elf->fd);
    free(elf->phdrs);
}

/* The address fields have the wire format's width, regardless of the host. */
#define GUEST_PHDR(bits, ph)                       \
    (GuestPhdr) {                                  \
        .p_type = le32toh((ph)->p_type),           \
        .p_flags = le32toh((ph)->p_flags),         \
        .p_offset = le##bits##toh((ph)->p_offset), \
        .p_vaddr = le##bits##toh((ph)->p_vaddr),   \
        .p_paddr = le##bits##toh((ph)->p_paddr),   \
        .p_filesz = le##bits##toh((ph)->p_filesz), \
        .p_align = le##bits##toh((ph)->p_align),   \
        .p_memsz = le##bits##toh((ph)->p_memsz),   \
    }

bool guest_elf_open(GuestElf* elf, const char* path, GuestElfFormat format) {
    struct stat st;
    union {
        Elf32_Ehdr e32;
        Elf64_Ehdr e64;
    } raw;
    /* The ELF header prefix through e_version is common to both formats. */
    const unsigned char* ident = raw.e64.e_ident;
    bool elf32 = format.elf_class == ELFCLASS32;
    size_t ehsize = elf32 ? sizeof(raw.e32) : sizeof(raw.e64);
    size_t phent = elf32 ? sizeof(Elf32_Phdr) : sizeof(Elf64_Phdr);
    GuestEhdr* eh = &elf->header;
    void* raw_phdrs = NULL;
    const char* reason = "invalid ELF header";
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        perror(path);
        return false;
    }
    *elf = (GuestElf){.fd = fd, .path = path};
    if (fstat(fd, &st) < 0 || st.st_size < 0 ||
        !pread_full(fd, &raw, ehsize, 0) ||
        memcmp(ident, ELFMAG, SELFMAG) || ident[EI_DATA] != ELFDATA2LSB ||
        ident[EI_VERSION] != EV_CURRENT || le32toh(raw.e64.e_version) != EV_CURRENT) {
        goto fail;
    }
    if (ident[EI_CLASS] != format.elf_class || le16toh(raw.e64.e_machine) != format.machine) {
        reason = "ELF is for a different architecture";
        goto fail;
    }
    if (format.elf_class != ELFCLASS32 && format.elf_class != ELFCLASS64) {
        goto fail;
    }
    *eh = (GuestEhdr){
        .e_type = le16toh(raw.e64.e_type),
        .e_entry = elf32 ? le32toh(raw.e32.e_entry) : le64toh(raw.e64.e_entry),
        .e_phoff = elf32 ? le32toh(raw.e32.e_phoff) : le64toh(raw.e64.e_phoff),
        .e_phnum = le16toh(elf32 ? raw.e32.e_phnum : raw.e64.e_phnum),
        .e_phentsize = le16toh(elf32 ? raw.e32.e_phentsize : raw.e64.e_phentsize),
    };
    if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) {
        goto fail;
    }
    uint64_t bytes = st.st_size;
    reason = "invalid ELF program header table";
    if (!eh->e_phnum || eh->e_phentsize != phent || eh->e_phoff > bytes ||
        eh->e_phnum > (bytes - eh->e_phoff) / phent) {
        goto fail;
    }
    size_t len = eh->e_phnum * phent;
    raw_phdrs = malloc(len);
    elf->phdrs = malloc(eh->e_phnum * sizeof(*elf->phdrs));
    if (!raw_phdrs || !elf->phdrs || !pread_full(fd, raw_phdrs, len, eh->e_phoff)) {
        goto fail;
    }
    bool loadable = false;
    for (unsigned i = 0; i < eh->e_phnum; i++) {
        GuestPhdr* p = &elf->phdrs[i];
        if (elf32) {
            const Elf32_Phdr* raw = raw_phdrs;
            *p = GUEST_PHDR(32, &raw[i]);
        } else {
            const Elf64_Phdr* raw = raw_phdrs;
            *p = GUEST_PHDR(64, &raw[i]);
        }
        if (p->p_type == PT_INTERP) {
            if (elf->interp) {
                reason = "multiple PT_INTERP entries";
                goto fail;
            }
            elf->interp = p;
        }
        if (p->p_type != PT_LOAD) {
            continue;
        }
        uint64_t end;
        if (p->p_filesz > p->p_memsz ||
            (p->p_filesz && (p->p_offset > bytes || p->p_filesz > bytes - p->p_offset)) ||
            __builtin_add_overflow((uint64_t)p->p_vaddr, (uint64_t)p->p_memsz, &end)) {
            reason = "invalid ELF load segment";
            goto fail;
        }
        loadable |= p->p_memsz != 0;
    }
    if (!loadable) {
        reason = "ELF has no loadable segments";
        goto fail;
    }
    free(raw_phdrs);
    return true;
fail:
    free(raw_phdrs);
    fprintf(stderr, "%s: %s\n", path, reason);
    guest_elf_close(elf);
    return false;
}

#undef GUEST_PHDR

bool guest_elf_load_segments(const GuestElf* elf, const GuestElfLoad* load,
                             GuestElfImage* image) {
    const GuestEhdr* eh = &elf->header;
    GuestElfImage layout = {
        .bias = load->bias,
        .start = UINT64_MAX,
        .phnum = eh->e_phnum,
        .phent = eh->e_phentsize,
    };
    if (__builtin_add_overflow((uint64_t)eh->e_entry, load->bias, &layout.entry)) {
        fprintf(stderr, "%s: ELF entry address overflows\n", elf->path);
        return false;
    }
    for (unsigned i = 0; i < eh->e_phnum; i++) {
        const GuestPhdr* ph = &elf->phdrs[i];
        if (ph->p_type != PT_LOAD || !ph->p_memsz) {
            continue;
        }
        uint64_t base = load->physical_mask ? ph->p_paddr & load->physical_mask : ph->p_vaddr;
        uint64_t addr, end;
        if (__builtin_add_overflow(base, load->bias, &addr) ||
            __builtin_add_overflow(addr, (uint64_t)ph->p_memsz, &end)) {
            fprintf(stderr, "%s: ELF segment %u address overflows\n", elf->path, i);
            return false;
        }
        if (load->segment && !load->segment(load->opaque, elf->fd, ph, addr)) {
            fprintf(stderr, "%s: cannot load ELF segment %u at %#" PRIx64 "\n",
                    elf->path, i, addr);
            return false;
        }
        if (ph->p_align > layout.align && !(ph->p_align & (ph->p_align - 1))) {
            layout.align = ph->p_align;
        }
        layout.start = addr < layout.start ? addr : layout.start;
        layout.end = end > layout.end ? end : layout.end;
        layout.executable_entry |= (ph->p_flags & PF_X) &&
                                   layout.entry >= addr && layout.entry < end;
        if (eh->e_phoff >= ph->p_offset && eh->e_phoff - ph->p_offset < ph->p_filesz) {
            uint64_t offset = eh->e_phoff - ph->p_offset;
            if ((uint64_t)layout.phnum * layout.phent <= ph->p_filesz - offset) {
                layout.phdr = addr + offset;
            }
        }
    }
    *image = layout;
    return true;
}

bool guest_elf_copy_segment(int fd, const GuestPhdr* ph, void* dest) {
    size_t memsz = ph->p_memsz;
    size_t filesz = ph->p_filesz;
    if (!dest || memsz != ph->p_memsz || !pread_full(fd, dest, filesz, ph->p_offset)) {
        return false;
    }
    anon_zero((char*)dest + filesz, memsz - filesz);
    return true;
}
