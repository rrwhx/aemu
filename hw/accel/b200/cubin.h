#ifndef AEMU_SM100_CUBIN_H
#define AEMU_SM100_CUBIN_H

#include "internal.h"

enum { B200_MAX_IMAGE = 64 << 20 };

typedef struct B200Section {
    uint32_t offset, size, index;
} B200Section;

/* The source ELF stays immutable. Each load owns a separate allocation
 * for globals and the relocated constant pointer table. */
typedef struct B200Image {
    const uint8_t* data;
    uint32_t bytes, table, count, names, names_size;
    B200Section info, symbols, globals, initialized, pointers, constants;
    uint32_t storage_bytes, bss_offset, init_offset, constants_offset;
    bool relocations;
} B200Image;

typedef struct B200Param {
    uint16_t offset, size;
} B200Param;

typedef struct B200Kernel {
    const char* name;
    B200Section text, bank[MAX_CB];
    uint32_t storage_bank[MAX_CB];
    uint32_t shared, stack, required[3], maximum[3];
    uint32_t cluster[3], max_cluster;
    bool explicit_cluster;
    uint16_t param_base, param_bytes, count;
    B200Param* params;
} B200Kernel;

size_t b200_image_extent(const void* data);
bool b200_image_open(B200Image* image, const void* data, size_t bytes);
typedef struct B200Link {
    uint64_t storage, image;
    uint8_t *data, *code;
} B200Link;
bool b200_image_link(const B200Image* image, const B200Link* link);
const char* b200_entry_at(const B200Image* image, uint64_t offset);
bool b200_global(const B200Image* image, const char* name, uint64_t* offset, size_t* size);
const char* b200_entry_name(const B200Image* image, unsigned index);
bool b200_kernel_open(const B200Image* image, const char* name, B200Kernel* kernel);
bool b200_cubin_clusters(const B200Kernel* kernel, GridShape* shape);
bool b200_kernel_layout(const B200Kernel* kernel, const GridShape* shape, unsigned shared,
                        unsigned* allocated);
bool b200_bind_kernel(B200* s, const B200Kernel* kernel, uint64_t image, uint64_t storage,
                      const GridShape* shape, uint32_t shared,
                      uint64_t param_addr, const void* params, size_t bytes);
bool b200_launch_kernel(B200* s, const B200Kernel* kernel, uint64_t image, uint64_t storage,
                        const GridShape* shape,
                        uint32_t shared, uint64_t param_addr, const void* params, size_t bytes);
void b200_cubin_geometry(B200* s);
bool b200_decodes(const uint8_t* instruction);

#endif
