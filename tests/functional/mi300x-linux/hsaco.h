#ifndef AEMU_TEST_MI300X_HSACO_H
#define AEMU_TEST_MI300X_HSACO_H

/* The unbound PCI test uses Linux ELF definitions and nolibc. The KFD
 * client supplies the corresponding libc declarations before this header. */
enum { HSACO_SIZE = 65536,
       AQL_PACKET_SIZE = 64 };

struct HsacoSymbol {
    const char* name;
    uint32_t offset;
};

#define VERIFY(expr)                                                   \
    do {                                                               \
        if (!(expr)) {                                                 \
            printf("HSACO failed at line %d (%s)\n", __LINE__, #expr); \
            return -1;                                                 \
        }                                                              \
    } while (0)

static bool hsaco_span(uint64_t off, uint64_t size, uint64_t limit) {
    return off <= limit && size <= limit - off;
}

/* Load the linked gfx942 code object at a common GPU virtual address.
 * The guest archive supplies an ELF with either one or both test kernels. */
static int hsaco_load(uint8_t* image, uint64_t base, struct HsacoSymbol* symbols, unsigned count) {
    static _Alignas(8) uint8_t object[HSACO_SIZE];
    for (unsigned i = 0; i < count; ++i) {
        symbols[i].offset = UINT32_MAX;
    }
    memset(image, 0, HSACO_SIZE);
    int fd = open("/gemm.hsaco", O_RDONLY);
    VERIFY(fd >= 0);
    long len = lseek(fd, 0, SEEK_END);
    bool valid = len >= (long)sizeof(Elf64_Ehdr) && len <= (long)sizeof(object) &&
                 !lseek(fd, 0, SEEK_SET) && read(fd, object, len) == len;
    VERIFY(!close(fd) && valid);
    const Elf64_Ehdr* eh = (const void*)object;
    VERIFY(!memcmp(object, "\177ELF", 4) && object[EI_CLASS] == ELFCLASS64);
    VERIFY(object[EI_DATA] == ELFDATA2LSB && object[EI_OSABI] == 64);
    VERIFY(eh->e_type == ET_DYN && eh->e_machine == 224 && (eh->e_flags & 255) == 0x4c);
    VERIFY(eh->e_phentsize == sizeof(Elf64_Phdr) && eh->e_shentsize == sizeof(Elf64_Shdr));
    VERIFY(!(eh->e_phoff & 7) && hsaco_span(eh->e_phoff, eh->e_phnum * sizeof(Elf64_Phdr), len));
    VERIFY(!(eh->e_shoff & 7) && hsaco_span(eh->e_shoff, eh->e_shnum * sizeof(Elf64_Shdr), len));
    const Elf64_Phdr* ph = (const void*)(object + eh->e_phoff);
    const Elf64_Shdr* sh = (const void*)(object + eh->e_shoff);
    unsigned end = 0;
    for (unsigned i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) {
            continue;
        }
        uint64_t addr = ph[i].p_vaddr;
        VERIFY(hsaco_span(ph[i].p_offset, ph[i].p_filesz, len));
        VERIFY(ph[i].p_filesz <= ph[i].p_memsz && hsaco_span(addr, ph[i].p_memsz, HSACO_SIZE));
        memcpy(image + addr, object + ph[i].p_offset, ph[i].p_filesz);
        if (end < addr + ph[i].p_memsz) {
            end = addr + ph[i].p_memsz;
        }
    }
    for (unsigned i = 0; i < eh->e_shnum; i++) {
        const Elf64_Shdr* s = sh + i;
        if (s->sh_type == SHT_RELA && (s->sh_flags & SHF_ALLOC)) {
            VERIFY(hsaco_span(s->sh_offset, s->sh_size, len) && !(s->sh_offset & 7));
            VERIFY(s->sh_entsize == sizeof(Elf64_Rela));
            VERIFY(!((unsigned)s->sh_size % sizeof(Elf64_Rela)));
            const Elf64_Rela* r = (const void*)(object + s->sh_offset);
            for (unsigned j = 0; j < (unsigned)s->sh_size / sizeof(*r); j++) {
                VERIFY(ELF64_R_TYPE(r[j].r_info) == 13 && hsaco_span(r[j].r_offset, 8, end));
                uint64_t v = base + r[j].r_addend; /* R_AMDGPU_RELATIVE64 */
                memcpy(image + r[j].r_offset, &v, sizeof(v));
            }
        }
        if (s->sh_type != SHT_DYNSYM) {
            continue;
        }
        VERIFY(s->sh_link < eh->e_shnum && s->sh_entsize == sizeof(Elf64_Sym));
        VERIFY(!((unsigned)s->sh_size % sizeof(Elf64_Sym)));
        const Elf64_Shdr* names = sh + s->sh_link;
        VERIFY(hsaco_span(names->sh_offset, names->sh_size, len));
        VERIFY(hsaco_span(s->sh_offset, s->sh_size, len) && !(s->sh_offset & 7));
        const Elf64_Sym* sym = (const void*)(object + s->sh_offset);
        for (unsigned j = 0; j < (unsigned)s->sh_size / sizeof(*sym); j++) {
            for (unsigned k = 0; k < count; k++) {
                const char* name = symbols[k].name;
                if (hsaco_span(sym[j].st_name, strlen(name) + 1, names->sh_size) &&
                    !strcmp((char*)object + names->sh_offset + sym[j].st_name, name)) {
                    VERIFY(sym[j].st_shndx != SHN_UNDEF && sym[j].st_size == 64);
                    VERIFY(!(sym[j].st_value & 63) && hsaco_span(sym[j].st_value, 64, end));
                    symbols[k].offset = sym[j].st_value;
                }
            }
        }
    }
    for (unsigned i = 0; i < count; i++) {
        unsigned kd = symbols[i].offset;
        VERIFY(kd != UINT32_MAX);
        uint64_t delta;
        memcpy(&delta, image + kd + 16, 8);
        uint64_t entry = kd + delta;
        VERIFY(!(entry & 255) && entry < end);
    }
    return end;
}

#undef VERIFY

static void put64(volatile uint32_t* p, unsigned off, uint64_t v) {
    p[off / 4] = v;
    p[off / 4 + 1] = v >> 32;
}

/* Use 32-bit stores for both the PCI aperture and shared CPU/GPU memory. */
static void hsaco_dispatch(volatile uint32_t* packet, const uint8_t* image,
                           uint64_t base, uint32_t kd, uint64_t args,
                           uint64_t signal, unsigned groups) {
    /* One wave per work-group. Publish the AQL header last. */
    uint32_t sizes[2];
    memcpy(sizes, image + kd, sizeof(sizes));
    packet[1] = 64 | (1u << 16);
    packet[2] = 1;
    packet[3] = groups * 64;
    packet[4] = packet[5] = 1;
    packet[6] = sizes[1];
    packet[7] = sizes[0];
    put64(packet, 32, base + kd);
    put64(packet, 40, args);
    put64(packet, 48, 0);
    put64(packet, 56, signal);
    __sync_synchronize();
    /* One-dimensional dispatch with system-scope acquire/release fences. */
    packet[0] = (1u << 16) | (2u << 11) | (2u << 9) | 2;
}

#endif
