#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/pread.h"
#include "qemu/units.h"
#include "exec/interp-control.h"
#include "exec/target.h"
#include "linux-user/interp.h"
#include "mmap.h"
#include "start.h"

#include <fcntl.h>
#include <sys/mman.h>

typedef struct LinuxLoad {
    CPUState* cpu;
    unsigned exec_prot;
} LinuxLoad;

#ifdef TARGET_AARCH64
/* Linux accepts up to 1 KiB of 8-byte aligned AArch64 GNU properties. */
static bool arm_elf_properties(const GuestElf* elf, unsigned* exec_prot) {
    for (unsigned i = 0; i < elf->header.e_phnum; i++) {
        const GuestPhdr* ph = &elf->phdrs[i];
        if (ph->p_type != PT_GNU_PROPERTY) {
            continue;
        }
        uint8_t data[1024];
        if (ph->p_filesz < 16 || ph->p_filesz > sizeof(data) ||
            !pread_full(elf->fd, data, ph->p_filesz, ph->p_offset) ||
            ldl_le_p(data) != 4 || ldl_le_p(data + 8) != NT_GNU_PROPERTY_TYPE_0 ||
            memcmp(data + 12, "GNU", 4)) {
            return false;
        }
        unsigned size = ldl_le_p(data + 4);
        if (size > ph->p_filesz - 16) {
            return false;
        }
        for (unsigned pos = 0; pos < size;) {
            const uint8_t* property = data + 16 + pos;
            if (size - pos < 8) {
                return false;
            }
            unsigned type = ldl_le_p(property), length = ldl_le_p(property + 4);
            if (length > size - pos - 8 || ROUND_UP(length, 8) > size - pos - 8) {
                return false;
            }
            if (type == GNU_PROPERTY_AARCH64_FEATURE_1_AND) {
                if (length != 4) {
                    return false;
                }
                if (ldl_le_p(property + 8) & GNU_PROPERTY_AARCH64_FEATURE_1_BTI) {
                    *exec_prot |= LINUX_USER_PROT_BTI;
                }
            }
            pos += 8 + ROUND_UP(length, 8);
        }
    }
    return true;
}
#endif

static bool map_segment(void* opaque, int fd, const GuestPhdr* ph, uint64_t addr) {
    LinuxLoad* load = opaque;
    CPUState* cpu = load->cpu;
    uint64_t page_size = linux_user_page_size(cpu);
    uint64_t page = ROUND_DOWN(addr, page_size);
    uint64_t prefix = addr - page;
    unsigned prot = ((ph->p_flags & PF_R) ? PROT_READ : 0) |
                    ((ph->p_flags & PF_W) ? PROT_WRITE : 0) |
                    ((ph->p_flags & PF_X) ? (PROT_EXEC | load->exec_prot) : 0);
    unsigned flags = MAP_FIXED | MAP_PRIVATE;

    if (!ph->p_filesz) {
        return linux_user_mmap(cpu, page, prefix + ph->p_memsz, prot,
                               flags | MAP_ANONYMOUS, -1, 0) >= 0;
    }

    if ((ph->p_offset & (page_size - 1)) != prefix ||
        linux_user_mmap(cpu, page, prefix + ph->p_filesz, prot,
                        flags, fd, ph->p_offset - prefix) < 0) {
        return false;
    }
    uint64_t file_end = addr + ph->p_filesz;
    uint64_t mem_end = addr + ph->p_memsz;
    if (file_end == mem_end) {
        return true;
    }
    uint64_t bss = ROUND_UP(file_end, page_size);
    if (bss != file_end) {
        uint64_t tail = bss - page_size;
        if (linux_user_mprotect(cpu, tail, page_size, prot | PROT_WRITE)) {
            return false;
        }
        /* ld.so's bootstrap allocator can use the rest of its final page. */
        size_t bytes = bss - file_end;
        memset(linux_user_host(cpu, file_end, bytes, PROT_WRITE), 0, bytes);
        if (linux_user_mprotect(cpu, tail, page_size, prot)) {
            return false;
        }
    }
    return bss >= mem_end ||
           linux_user_mmap(cpu, bss, mem_end - bss, prot, flags | MAP_ANONYMOUS, -1, 0) >= 0;
}

/* Reserve one span for all PT_LOADs so fixed segment mappings stay inside
 * this image. The load bias of ET_DYN must satisfy every segment alignment. */
static int64_t reserve_image(CPUState* cpu, const GuestElfImage* layout,
                             bool pie, bool main_image) {
    uint64_t page = linux_user_page_size(cpu);
    uint64_t base = ROUND_DOWN(layout->start, page);
    uint64_t span = layout->end - base;
    unsigned flags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
    if (!pie) {
        return linux_user_mmap(cpu, base, span, PROT_NONE, flags | MAP_FIXED_NOREPLACE, -1, 0);
    }
    uint64_t align = MAX(page, layout->align);
    uint64_t size;
    if (__builtin_add_overflow(span, align - page, &size) || size > INT64_MAX - page) {
        return -ENOMEM;
    }
    /* Keep the interpreter out of the main executable's brk growth area. */
    uint64_t hint = MAX(base, main_image ? SZ_64M : SZ_1G);
    int64_t mapping = linux_user_mmap(cpu, hint, size, PROT_NONE, flags, -1, 0);
    if (mapping < 0) {
        return mapping;
    }
    uint64_t skip = (base - (uint64_t)mapping) & (align - 1);
    uint64_t addr = mapping + skip;
    uint64_t end = ROUND_UP(addr + span, page);
    uint64_t limit = mapping + ROUND_UP(size, page);
    if ((skip && linux_user_munmap(cpu, mapping, skip)) ||
        (limit > end && linux_user_munmap(cpu, end, limit - end))) {
        return -ENOMEM;
    }
    return addr;
}

static bool load_elf(CPUState* cpu, const char* filename, GuestElfImage* image,
                     char* interpreter) {
    GuestElf elf;
    if (!guest_elf_open(&elf, filename, interp_target.elf)) {
        return false;
    }
    if (interpreter && elf.interp) {
        const GuestPhdr* ph = elf.interp;
        if (ph->p_filesz < 2 || ph->p_filesz > PATH_MAX ||
            !pread_full(elf.fd, interpreter, ph->p_filesz, ph->p_offset) ||
            !interpreter[0] || interpreter[ph->p_filesz - 1] != '\0') {
            fprintf(stderr, "%s: invalid PT_INTERP path\n", filename);
            guest_elf_close(&elf);
            return false;
        }
    }
    LinuxLoad context = {.cpu = cpu};
#ifdef TARGET_AARCH64
    /* The interpreter sets BTI permissions for a dynamically linked executable. */
    if ((!interpreter || !elf.interp) && cpu_isar_feature(aa64_bti, cpu_env(cpu)) &&
        !arm_elf_properties(&elf, &context.exec_prot)) {
        guest_elf_close(&elf);
        return false;
    }
#endif
    bool loaded = false;
    GuestElfImage layout;
    if (guest_elf_load_segments(&elf, &(GuestElfLoad){0}, &layout) && layout.executable_entry) {
        uint64_t page_size = linux_user_page_size(cpu);
        uint64_t base = ROUND_DOWN(layout.start, page_size);
        bool pie = elf.header.e_type == ET_DYN;
        int64_t mapped = reserve_image(cpu, &layout, pie, interpreter != NULL);
        if (mapped >= 0 && (uint64_t)mapped >= base) {
            GuestElfLoad load = {.bias = mapped - base, .segment = map_segment, .opaque = &context};
            loaded = guest_elf_load_segments(&elf, &load, image);
        }
    }
    if (!loaded) {
        fprintf(stderr, "%s: cannot load ELF segments or entry point\n", filename);
    }
    guest_elf_close(&elf);
    return loaded;
}

bool linux_user_start(CPUState* cpu, char** argv, char** envp, const char* prefix) {
    if (!linux_user_memory_init(cpu)) {
        perror("guest address space");
        return false;
    }
    uint64_t page_size = linux_user_page_size(cpu);

    if (prefix && *prefix && strcmp(prefix, "/")) {
        cpu->runtime.user.interp_prefix = realpath(prefix, NULL);
        if (!cpu->runtime.user.interp_prefix) {
            perror(prefix);
            return false;
        }
    }
    char interpreter[PATH_MAX] = "";
    GuestElfImage image, loader = {0};
    if (!load_elf(cpu, argv[0], &image, interpreter)) {
        return false;
    }
    /* Keep argv[0] for AT_EXECFN. Like QEMU linux-user, resolve exe once
     * at startup so the loader can close its fd before entering the guest. */
    cpu->runtime.user.exec_path = realpath(argv[0], NULL);
    if (!cpu->runtime.user.exec_path) {
        perror(argv[0]);
        return false;
    }
    if (*interpreter) {
        linux_user_resolve_path(cpu, interpreter, LINUX_PATH_LOOKUP);
        if (!load_elf(cpu, interpreter, &loader, NULL)) {
            return false;
        }
    }

    uint64_t hint = interp_target.user_stack_top ? interp_target.user_stack_top - LINUX_USER_STACK_SIZE - page_size : 0;
    int64_t bottom = linux_user_mmap(cpu, hint, page_size + LINUX_USER_STACK_SIZE, PROT_NONE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (bottom < 0 ||
        linux_user_mprotect(cpu, bottom + page_size, LINUX_USER_STACK_SIZE,
                            PROT_READ | PROT_WRITE)) {
        fputs("could not map guest stack\n", stderr);
        return false;
    }
    const LinuxUserStack stack = {
        .bottom = bottom + page_size,
        .top = bottom + page_size + LINUX_USER_STACK_SIZE,
        .page_size = page_size,
        .interp_base = loader.bias,
    };
    uint64_t sp = linux_user_build_stack(cpu, &image, &stack, argv, envp);
    if (!sp) {
        return false;
    }
    uint64_t brk = ROUND_UP(image.end, page_size);
    /* As in QEMU, allow heap growth when the interpreter landed directly
     * above the executable, including fixed-address interpreters. */
    if (*interpreter && loader.start >= brk && loader.start - brk < SZ_16M) {
        brk = ROUND_UP(loader.end, page_size);
    }
    cpu->runtime.user.brk = cpu->runtime.user.brk_min = brk;
    interp_write_reg(cpu, INTERP_REG_PC, *interpreter ? loader.entry : image.entry);
    interp_write_reg(cpu, interp_target.sp_reg, sp);
    return linux_user_init_registers(cpu);
}
