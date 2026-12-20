/* Prefer a native SM100 ELF. Only assemble PTX if no usable native
 * record exists and the caller explicitly selected ptxas. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "internal.h"
#include <elf.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>

#ifdef HAVE_LIBZSTD
#include <zstd.h>
#endif

enum { FAT_MAGIC = 0xba55ed50,
       FAT_HEADER = 16,
       RECORD_HEADER = 64,
       FAT_PTX = 1,
       FAT_ELF = 2,
       FAT_LZ4 = 0x2000,
       FAT_ZSTD = 0x8000 };

/* CUDA 12 uses a single raw LZ4 block. Lengths are bounded by the
 * 64 MiB image and record limits before any pointer arithmetic. */
static bool block_length(const uint8_t** src, const uint8_t* end, size_t* length) {
    if (*length == 15) {
        unsigned extra;
        do {
            if (*src == end || *length > B200_MAX_IMAGE) {
                return false;
            }
            extra = *(*src)++;
            *length += extra;
        } while (extra == 255);
    }
    return true;
}

static bool unpack_lz4(uint8_t* dst, const CudaImage* image) {
    const uint8_t* src = image->data;
    const uint8_t* end = src + image->compressed;
    size_t pos = 0;
    while (src < end) {
        unsigned token = *src++;
        size_t literals = token >> 4, match = token & 15;
        if (!block_length(&src, end, &literals) || literals > (size_t)(end - src) ||
            literals > image->size - pos) {
            return false;
        }
        memcpy(dst + pos, src, literals);
        src += literals;
        pos += literals;
        if (src == end) {
            return pos == image->size;
        }
        if (end - src < 2) {
            return false;
        }
        unsigned distance = lduw_le_p(src);
        src += 2;
        if (!distance || distance > pos || !block_length(&src, end, &match) ||
            match + 4 > image->size - pos) {
            return false;
        }
        /* Matches may reuse bytes produced earlier in the same match. */
        for (size_t i = 0; i < match + 4; i++, pos++) {
            dst[pos] = dst[pos - distance];
        }
    }
    return false;
}

CUresult cuda_copy_image(void* dst, const CudaImage* image) {
    switch (image->codec) {
    case 0:
        memcpy(dst, image->data, image->size);
        return CUDA_SUCCESS;
    case FAT_LZ4:
        return unpack_lz4(dst, image) ? CUDA_SUCCESS : CUDA_ERROR_INVALID_IMAGE;
#ifdef HAVE_LIBZSTD
    case FAT_ZSTD:
        return ZSTD_decompress(dst, image->size, image->data, image->compressed) == image->size
                   ? CUDA_SUCCESS
                   : CUDA_ERROR_INVALID_IMAGE;
#endif
    default:
        return CUDA_ERROR_NOT_SUPPORTED;
    }
}

static CUresult select_image(CudaImage* image, bool* ptx) {
    const uint8_t* p = image->data;
    size_t left = image->size;
    if (left < FAT_HEADER) {
        return CUDA_ERROR_INVALID_IMAGE;
    }
    if (ldl_le_p(p) != FAT_MAGIC) {
        if (left >= sizeof(Elf64_Ehdr) && !memcmp(p, ELFMAG, SELFMAG) && p[49] != 100) {
            return CUDA_ERROR_NO_BINARY_FOR_GPU;
        }
        return CUDA_SUCCESS;
    }
    unsigned header = lduw_le_p(p + 6);
    uint64_t payload = ldq_le_p(p + 8);
    if (lduw_le_p(p + 4) != 1 || header < FAT_HEADER || header > left || payload > left - header) {
        return CUDA_ERROR_INVALID_IMAGE;
    }
    p += header;
    left = payload;
    unsigned best = 0;
    CUresult err = CUDA_ERROR_NO_BINARY_FOR_GPU;
    while (left) {
        if (left < RECORD_HEADER) {
            return CUDA_ERROR_INVALID_IMAGE;
        }
        unsigned type = lduw_le_p(p), arch = ldl_le_p(p + 28);
        uint32_t h = ldl_le_p(p + 4);
        uint64_t n = ldq_le_p(p + 8);
        if (h < RECORD_HEADER || h > left || n > left - h) {
            return CUDA_ERROR_INVALID_IMAGE;
        }
        const uint8_t* record = p;
        left -= h + n;
        p += h + n;
        if (!(type == FAT_ELF && arch == 100) &&
            !(type == FAT_PTX && arch > best && arch <= 100)) {
            continue;
        }
        CudaImage candidate = {.data = record + h, .size = n};
        uint64_t raw = ldq_le_p(record + 56);
        if (raw) {
            candidate.compressed = ldl_le_p(record + 16);
            if (!candidate.compressed || candidate.compressed > n || raw > B200_MAX_IMAGE) {
                return CUDA_ERROR_INVALID_IMAGE;
            }
            candidate.size = raw;
            candidate.codec = ldl_le_p(record + 40) & (FAT_LZ4 | FAT_ZSTD);
            if (candidate.codec != FAT_LZ4
#ifdef HAVE_LIBZSTD
                && candidate.codec != FAT_ZSTD
#endif
            ) {
                err = CUDA_ERROR_NOT_SUPPORTED;
                continue;
            }
        }
        *image = candidate;
        if (type == FAT_ELF) {
            return CUDA_SUCCESS;
        }
        best = arch;
    }
    *ptx = best != 0;
    return best ? CUDA_SUCCESS : err;
}

static bool is_ptx(const uint8_t* data, size_t size) {
    while (size && strchr(" \t\r\n", data[0]) && data[0]) {
        data++;
        size--;
    }
    return size >= 8 && (!memcmp(data, ".version", 8) || !memcmp(data, "//", 2) ||
                         !memcmp(data, "/*", 2));
}

/* Optional load-time assembly. Invoke the selected assembler directly and
 * keep its input and output anonymous. The native path needs no toolkit. */
static CUresult assemble(CUmodule* mod, const uint8_t* data, size_t size) {
    const char* tool = getenv("AEMU_CUDA_PTXAS");
    if (!tool || tool[0] != '/') {
        return CUDA_ERROR_NOT_SUPPORTED;
    }
    int src = memfd_create("aemu.ptx", 0);
    int dst = memfd_create("aemu.cubin", 0);
    CUresult rc = CUDA_ERROR_INVALID_PTX;
    if (src < 0 || dst < 0 || write(src, data, size) != (ssize_t)size) {
        goto done;
    }
    char input[64], output[64];
    snprintf(input, sizeof(input), "/proc/self/fd/%d", src);
    snprintf(output, sizeof(output), "/proc/self/fd/%d", dst);
    char* argv[] = {(char*)tool, "-arch=sm_100a", input, "-o", output, NULL};
    pid_t pid;
    if (posix_spawn(&pid, tool, NULL, NULL, argv, environ)) {
        rc = CUDA_ERROR_FILE_NOT_FOUND;
        goto done;
    }
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            goto done;
        }
    }
    if (WIFEXITED(status) && !WEXITSTATUS(status)) {
        off_t bytes = lseek(dst, 0, SEEK_END);
        if (bytes > 0 && bytes <= B200_MAX_IMAGE) {
            void* image = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, dst, 0);
            if (image != MAP_FAILED) {
                rc = cuda_load_elf(mod, &(CudaImage){.data = image, .size = bytes});
                munmap(image, bytes);
            }
        }
    }
done:
    if (src >= 0) {
        close(src);
    }
    if (dst >= 0) {
        close(dst);
    }
    return rc;
}

CUresult aemu_cuda_load(CUmodule* out, const void* data, size_t size) {
    if (!out || !data) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    if (!size || size > B200_MAX_IMAGE) {
        return CUDA_ERROR_INVALID_IMAGE;
    }
    if (is_ptx(data, size)) {
        return assemble(out, data, size);
    }
    CudaImage image = {.data = data, .size = size};
    bool ptx = false;
    CUresult rc = select_image(&image, &ptx);
    if (rc || !ptx) {
        return rc ? rc : cuda_load_elf(out, &image);
    }
    uint8_t* text = malloc(image.size);
    if (!text) {
        return CUDA_ERROR_OUT_OF_MEMORY;
    }
    rc = cuda_copy_image(text, &image);
    if (!rc) {
        size_t length = strnlen((char*)text, image.size);
        rc = is_ptx(text, length) ? assemble(out, text, length) : CUDA_ERROR_INVALID_PTX;
    }
    free(text);
    return rc;
}

/* As in the driver ABI, the unbounded pointer entry point requires a
 * caller-owned complete image. Files always use the sized entry point. */
CUresult cuModuleLoadData(CUmodule* mod, const void* data) {
    const uint8_t* p = data;
    if (!p || !mod) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    uint64_t offset, bytes;
    if (ldl_le_p(p) == FAT_MAGIC) {
        offset = lduw_le_p(p + 6);
        bytes = ldq_le_p(p + 8);
    } else if (!memcmp(p, ELFMAG, SELFMAG)) {
        return aemu_cuda_load(mod, data, b200_image_extent(data));
    } else {
        return aemu_cuda_load(mod, p, strnlen((const char*)p, B200_MAX_IMAGE));
    }
    if (offset > B200_MAX_IMAGE || bytes > B200_MAX_IMAGE - offset) {
        return CUDA_ERROR_INVALID_IMAGE;
    }
    return aemu_cuda_load(mod, data, offset + bytes);
}

CUresult cuModuleLoadFatBinary(CUmodule* mod, const void* data) {
    return cuModuleLoadData(mod, data);
}

CUresult cuModuleLoad(CUmodule* mod, const char* path) {
    if (!mod || !path) {
        return CUDA_ERROR_INVALID_VALUE;
    }
    FILE* file = fopen(path, "rb");
    if (!file) {
        return CUDA_ERROR_FILE_NOT_FOUND;
    }
    CUresult rc = CUDA_ERROR_INVALID_IMAGE;
    if (!fseek(file, 0, SEEK_END)) {
        long size = ftell(file);
        if (size > 0 && size <= B200_MAX_IMAGE && !fseek(file, 0, SEEK_SET)) {
            uint8_t* data = malloc(size);
            if (!data) {
                rc = CUDA_ERROR_OUT_OF_MEMORY;
            } else if (fread(data, 1, size, file) == size) {
                rc = aemu_cuda_load(mod, data, size);
            }
            free(data);
        }
    }
    fclose(file);
    return rc;
}
