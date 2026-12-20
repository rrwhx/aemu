/* Per-open Linux-user process snapshots, as in QEMU's maybe_do_fake_open. */
#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "exec/interp-runtime.h"
#include "uaccess.h"
#include "mmap.h"
#include "abi.h"
#include <fcntl.h>
#include <inttypes.h>

static bool write_auxv(CPUState* cpu, FILE* out) {
    const LinuxUserMemory* mem = cpu->runtime.user.memory;
    void* data = linux_user_host(cpu, mem->auxv, mem->auxv_size, PROT_READ);
    if (!data) {
        errno = EFAULT;
        return false;
    }
    return fwrite(data, 1, mem->auxv_size, out) == mem->auxv_size;
}

static bool write_cmdline(CPUState* cpu, FILE* out) {
    for (char** arg = cpu->runtime.user.memory->argv; *arg; ++arg) {
        size_t bytes = strlen(*arg) + 1;
        if (fwrite(*arg, 1, bytes, out) != bytes) {
            return false;
        }
    }
    return true;
}

/* Intersect the two sorted maps. Guest ranges and permissions are authoritative.
 * The host supplies only backing file metadata and the shared/private bit. */
static bool write_maps(CPUState* cpu, FILE* out) {
    const LinuxUserMemory* mem = cpu->runtime.user.memory;
    FILE* maps = fopen("/proc/self/maps", "re");
    if (!maps) {
        return false;
    }
    char* line = NULL;
    size_t capacity = 0, i = 0;
    while (i < mem->count && getline(&line, &capacity, maps) >= 0) {
        uint64_t first, last, offset, inode;
        unsigned major_id, minor_id;
        int pos;
        char flags[5];
        if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s %" SCNx64 " %x:%x %" SCNu64 " %n",
                   &first, &last, flags, &offset, &major_id, &minor_id, &inode, &pos) != 7) {
            continue;
        }
        line[strcspn(line, "\n")] = 0;
        while (i < mem->count) {
            const UserMapping* map = &mem->maps[i];
            uint64_t start = mem->guest_base + map->start;
            uint64_t end = mem->guest_base + map->end;
            if (start >= last) {
                break;
            }
            if (end > first) {
                uint64_t lo = MAX(start, first) - mem->guest_base;
                uint64_t hi = MIN(end, last) - mem->guest_base;
                const char* name = inode ? line + pos : "";
                if (lo == mem->stack_start) {
                    name = "[stack]";
                } else if (lo == cpu->runtime.user.brk_min && lo < cpu->runtime.user.brk) {
                    name = "[heap]";
                }
                uint64_t file_offset = inode ? offset + MAX(start, first) - first : 0;
                int width = 2 * sizeof(GuestWord);
                fprintf(out, "%0*" PRIx64 "-%0*" PRIx64 " %c%c%c%c %08" PRIx64 " %02x:%02x %" PRIu64 "%s%s\n",
                        width, lo, width, hi, map->prot & PROT_READ ? 'r' : '-',
                        map->prot & PROT_WRITE ? 'w' : '-', map->prot & PROT_EXEC ? 'x' : '-',
                        flags[3], file_offset, major_id, minor_id, inode, *name ? " " : "", name);
            }
            if (end > last) {
                break;
            }
            ++i;
        }
    }
    bool ok = !ferror(maps) && !ferror(out);
    free(line);
    fclose(maps);
    return ok;
}

#if defined(TARGET_AARCH64) || defined(TARGET_LOONGARCH64)
static void print_features(FILE* out, uint64_t bits, const char* const* names, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (names[i] && (bits & (UINT64_C(1) << i))) {
            fprintf(out, " %s", names[i]);
        }
    }
}
#endif

#if defined(TARGET_AARCH64) || defined(TARGET_LOONGARCH64) || defined(TARGET_RISCV64)
static bool write_cpuinfo(CPUState* cpu, FILE* out) {
    const CPUArchState* env = cpu_env(cpu);
    fputs("processor\t: 0\n", out);
#ifdef TARGET_RISCV64
    const RISCVCPUConfig* cfg = riscv_cpu_cfg(env);
    uint32_t misa = env->misa_ext;
    fputs("hart\t\t: 0\nisa\t\t: rv64", out);
    for (const char* p = "imafdcbv"; *p; ++p) {
        if (misa & (1u << (*p - 'a'))) {
            fputc(*p, out);
        }
    }
#define FIXED(name, enabled, bit) \
    if (enabled)                  \
        fputs("_" #name, out);
#define OPTION FIXED
#include "isa-features.inc"
#undef OPTION
#undef FIXED
    fprintf(out, "\nuarch\t\t: %s\n", cpu->model_name);
#else
    InterpHWCaps caps = interp_cpu_features(cpu, NULL);
#ifdef TARGET_AARCH64
    /* Linux arm64 feature spellings in AT_HWCAP and AT_HWCAP2 bit order. */
    static const char* const features[] = {
        "fp",
        "asimd",
        "evtstrm",
        "aes",
        "pmull",
        "sha1",
        "sha2",
        "crc32",
        "atomics",
        "fphp",
        "asimdhp",
        "cpuid",
        "asimdrdm",
        "jscvt",
        "fcma",
        "lrcpc",
        "dcpop",
        "sha3",
        "sm3",
        "sm4",
        "asimddp",
        "sha512",
        "sve",
        "asimdfhm",
        "dit",
        "uscat",
        "ilrcpc",
        "flagm",
        "ssbs",
        "sb",
        "paca",
        "pacg",
        "gcs",
        "cmpbr",
        "fprcvt",
        "f8mm8",
        "f8mm4",
        "sve_f16mm",
        "sve_eltperm",
        "sve_aes2",
        "sve_bfscale",
        "sve2p2",
        "sme2p2",
        "sme_sbitperm",
        "sme_aes",
        "sme_sfexpa",
        "sme_stmop",
        "sme_smop4",
    };
    static const char* const extra[] = {
        "dcpodp",
        "sve2",
        "sveaes",
        "svepmull",
        "svebitperm",
        "svesha3",
        "svesm4",
        "flagm2",
        "frint",
        "svei8mm",
        "svef32mm",
        "svef64mm",
        "svebf16",
        "i8mm",
        "bf16",
        "dgh",
        "rng",
        "bti",
        "mte",
        "ecv",
        "afp",
        "rpres",
        "mte3",
        "sme",
        "sme_i16i64",
        "sme_f64f64",
        "sme_i8i32",
        "sme_f16f32",
        "sme_b16f32",
        "sme_f32f32",
        "sme_fa64",
        "wfxt",
        "ebf16",
        "sve_ebf16",
        "cssc",
        "rprfm",
        "sve2p1",
        "sme2",
        "sme2p1",
        "sme_i16i32",
        "sme_bi32i32",
        "sme_b16b16",
        "sme_f16f16",
        "mops",
        "hbc",
        "sve_b16b16",
        "lrcpc3",
        "lse128",
        "fpmr",
        "lut",
        "faminmax",
        "f8cvt",
        "f8fma",
        "f8dp4",
        "f8dp2",
        "f8e4m3",
        "f8e5m2",
        "sme_lutv2",
        "sme_f8f16",
        "sme_f8f32",
        "sme_sf8fma",
        "sme_sf8dp4",
        "sme_sf8dp2",
        "poe",
    };
    uint32_t midr = env->cfg.model->midr;
    fputs("Features\t:", out);
    print_features(out, caps.hwcap, features, ARRAY_SIZE(features));
    print_features(out, caps.hwcap2, extra, ARRAY_SIZE(extra));
    fprintf(out, "\nCPU implementer\t: 0x%02x\nCPU architecture: 8\nCPU variant\t: 0x%x\n"
                 "CPU part\t: 0x%03x\nCPU revision\t: %u\n",
            midr >> 24, (midr >> 20) & 15, (midr >> 4) & 4095, midr & 15);
#else
    static const char* const features[] = {"cpucfg", "lam", "ual", "fpu", "lsx", "lasx", "crc32"};
    fprintf(out, "CPU Family\t: Loongson-64bit\nModel Name\t: %s\nPRID\t\t: %s (%08x)\nFeatures\t:",
            cpu->model_name, cpu->model_name, env->cpucfg[0]);
    print_features(out, caps.hwcap, features, ARRAY_SIZE(features));
    fputc('\n', out);
#endif
#endif
    fputc('\n', out);
    return !ferror(out);
}
#endif

int linux_user_openat(CPUState* cpu, int dirfd, char* path, unsigned flags, unsigned mode) {
    const char* slash = strrchr(path, '/');
    const char* name = slash ? slash + 1 : path;
    static const struct {
        const char* name;
        const char* dir;
        bool (*write)(CPUState*, FILE*);
    } files[] = {
        {"auxv", "/proc/self", write_auxv},
        {"cmdline", "/proc/self", write_cmdline},
        {"maps", "/proc/self", write_maps},
#if defined(TARGET_AARCH64) || defined(TARGET_LOONGARCH64) || defined(TARGET_RISCV64)
        {"cpuinfo", "/proc", write_cpuinfo},
#endif
    };
    for (size_t i = 0; i < ARRAY_SIZE(files); ++i) {
        if (strcmp(name, files[i].name) || !linux_user_in_directory(dirfd, path, files[i].dir)) {
            continue;
        }
        if ((flags & (O_PATH | O_DIRECTORY)) || ((flags & O_EXCL) && (flags & O_CREAT))) {
            break;
        }
        if ((flags & O_ACCMODE) != O_RDONLY) {
            errno = EACCES;
            return -1;
        }
        int fd = memfd_create("aemu-proc", MFD_CLOEXEC);
        if (fd < 0) {
            return -1;
        }
        FILE* out = fdopen(fd, "w");
        if (!out) {
            close(fd);
            return -1;
        }
        int result = -1;
        if (files[i].write(cpu, out) && !fflush(out)) {
            char link[64];
            snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
            result = open(link, O_RDONLY | (flags & (O_CLOEXEC | O_NONBLOCK)));
        }
        int error = errno;
        fclose(out);
        errno = error;
        return result;
    }
    return openat(dirfd, path, flags, mode);
}
