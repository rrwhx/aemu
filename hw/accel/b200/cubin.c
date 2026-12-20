/* Linked SM100 ELF modules. The host driver and the two AEMU test
 * transports use the same section, argument and relocation rules. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "cubin.h"
#include <elf.h>

typedef B200Image Image;
typedef B200Section Section;

static bool span(const Image* m, uint64_t offset, uint64_t size) {
    return offset <= m->bytes && size <= m->bytes - offset;
}

static const uint8_t* header(const Image* m, unsigned i) {
    return m->data + m->table + i * sizeof(Elf64_Shdr);
}

static const char* section_name(const Image* m, unsigned i) {
    return (const char*)m->data + m->names + ldl_le_p(header(m, i));
}

static Section section(const Image* m, unsigned i) {
    const uint8_t* sh = header(m, i);
    return (Section){ldq_le_p(sh + 24), ldq_le_p(sh + 32), i};
}

static bool reserve(Image* m, Section sec, uint32_t* offset) {
    if (!sec.index) {
        return true;
    }
    uint64_t align = MAX(16, ldq_le_p(header(m, sec.index) + 48));
    if (align > 256 || (align & (align - 1))) {
        return false;
    }
    *offset = (m->storage_bytes + align - 1) & -align;
    if (sec.size > B200_MAX_IMAGE - *offset) {
        return false;
    }
    m->storage_bytes = *offset + sec.size;
    return true;
}

static bool image_layout(Image* m, const void* data, size_t bytes, size_t* extent) {
    const uint8_t* e = data;
    if (!e || bytes < sizeof(Elf64_Ehdr) || bytes > B200_MAX_IMAGE ||
        memcmp(e, ELFMAG, SELFMAG) || e[EI_CLASS] != ELFCLASS64 ||
        e[EI_DATA] != ELFDATA2LSB || e[EI_OSABI] != 0x41 ||
        lduw_le_p(e + 16) != ET_EXEC || lduw_le_p(e + 18) != EM_CUDA ||
        e[49] != 100 || lduw_le_p(e + 58) != sizeof(Elf64_Shdr)) {
        return false;
    }
    uint64_t table = ldq_le_p(e + 40);
    unsigned n = lduw_le_p(e + 60), strings = lduw_le_p(e + 62);
    *m = (Image){.data = data, .bytes = bytes, .count = n};
    if (!strings || strings >= n || !span(m, table, n * sizeof(Elf64_Shdr))) {
        return false;
    }
    m->table = table;
    *extent = table + n * sizeof(Elf64_Shdr);
    for (unsigned i = 1; i < n; i++) {
        const uint8_t* sh = header(m, i);
        uint64_t off = ldq_le_p(sh + 24), size = ldq_le_p(sh + 32);
        if (size > B200_MAX_IMAGE) {
            return false;
        }
        if (ldl_le_p(sh + 4) != SHT_NOBITS) {
            if (!span(m, off, size)) {
                return false;
            }
            *extent = MAX(*extent, off + size);
        }
    }
    return true;
}

/* The pointer-only Driver ABI promises a complete image, but does not
 * require its section table to follow the last file-backed section. */
size_t b200_image_extent(const void* data) {
    Image image;
    size_t extent;
    return image_layout(&image, data, B200_MAX_IMAGE, &extent) ? extent : 0;
}

bool b200_image_open(Image* m, const void* data, size_t bytes) {
    const uint8_t* e = data;
    size_t extent;
    if (!image_layout(m, data, bytes, &extent)) {
        return false;
    }
    unsigned n = m->count;
    const uint8_t* str = header(m, lduw_le_p(e + 62));
    uint64_t base = ldq_le_p(str + 24), len = ldq_le_p(str + 32);
    if (!len || !span(m, base, len) || e[base + len - 1]) {
        return false;
    }
    m->names = base;
    m->names_size = len;
    for (unsigned i = 1; i < n; i++) {
        const uint8_t* sh = header(m, i);
        unsigned type = ldl_le_p(sh + 4);
        uint64_t size = ldq_le_p(sh + 32);
        if (ldl_le_p(sh) >= len) {
            return false;
        }
        const char* name = section_name(m, i);
        Section* dst = NULL;
        if (!strcmp(name, ".nv.info")) {
            dst = &m->info;
        } else if (type == SHT_SYMTAB) {
            if (ldq_le_p(sh + 56) != sizeof(Elf64_Sym) || size % sizeof(Elf64_Sym)) {
                return false;
            }
            dst = &m->symbols;
        } else if (!strcmp(name, ".nv.global")) {
            if (type != SHT_NOBITS) {
                return false;
            }
            dst = &m->globals;
        } else if (!strcmp(name, ".nv.global.init")) {
            dst = &m->initialized;
        } else if (!strcmp(name, ".nv.constant3")) {
            dst = &m->constants;
        } else if (!strcmp(name, ".nv.constant4")) {
            dst = &m->pointers;
        }
        if (dst) {
            if (dst->index || (type == SHT_NOBITS && dst != &m->globals)) {
                return false;
            }
            *dst = section(m, i);
        }
        if ((type == SHT_RELA || type == SHT_REL) && size) {
            unsigned target = ldl_le_p(sh + 44);
            if (target >= n) {
                return false;
            }
            if (target && (ldq_le_p(header(m, target) + 8) & SHF_ALLOC)) {
                m->relocations = true;
            }
        }
    }
    m->storage_bytes = m->pointers.size;
    return reserve(m, m->constants, &m->constants_offset) &&
           reserve(m, m->initialized, &m->init_offset) &&
           reserve(m, m->globals, &m->bss_offset);
}

static const uint8_t* symbol(const Image* m, unsigned index) {
    if (index >= m->symbols.size / sizeof(Elf64_Sym)) {
        return NULL;
    }
    return m->data + m->symbols.offset + index * sizeof(Elf64_Sym);
}

/* CUDA data symbols and relocation destinations share one allocation.
 * Only initialized sections can be relocation targets. */
static bool storage_section(const Image* m, unsigned index, uint64_t* base, uint64_t* size) {
    if (!index) {
        return false;
    }
    if (index == m->constants.index) {
        *base = m->constants_offset;
    } else if (index == m->initialized.index) {
        *base = m->init_offset;
    } else if (index == m->globals.index) {
        *base = m->bss_offset;
    } else if (index == m->pointers.index) {
        *base = 0;
    } else {
        return false;
    }
    *size = section(m, index).size;
    return true;
}

static bool global_offset(const Image* m, const uint8_t* sym, int64_t addend, uint64_t* offset) {
    uint64_t size, value = ldq_le_p(sym + 8);
    if (!storage_section(m, lduw_le_p(sym + 6), offset, &size) ||
        value > size || ldq_le_p(sym + 16) > size - value ||
        __builtin_add_overflow(value, addend, &value) || value > size) {
        return false;
    }
    *offset += value;
    return true;
}

static const char* symbol_name(const Image* m, const uint8_t* sym) {
    unsigned strings = ldl_le_p(header(m, m->symbols.index) + 40);
    if (!strings || strings >= m->count || ldl_le_p(header(m, strings) + 4) != SHT_STRTAB) {
        return NULL;
    }
    Section names = section(m, strings);
    const char* str = (const char*)m->data + names.offset;
    unsigned at = ldl_le_p(sym);
    return at < names.size && !str[names.size - 1] ? str + at : NULL;
}

bool b200_global(const Image* m, const char* name, uint64_t* offset, size_t* size) {
    for (unsigned i = 1; i < m->symbols.size / sizeof(Elf64_Sym); i++) {
        const uint8_t* sym = symbol(m, i);
        const char* str = symbol_name(m, sym);
        if (str && !strcmp(str, name) && ELF64_ST_TYPE(sym[4]) == STT_OBJECT &&
            global_offset(m, sym, 0, offset)) {
            *size = ldq_le_p(sym + 16);
            return true;
        }
    }
    return false;
}

/* Relocation forms emitted by nvlink for SM100. Function addresses
 * passed to the device runtime identify a module entry, not a host PC. */
enum {
    CUDA_ABS64 = 0x02,
    CUDA_GLOBAL64 = 0x04,
    CUDA_FUNCTION64 = 0x23,
    CUDA_IMM_LO = 0x38,
    CUDA_IMM_HI = 0x39,
    CUDA_FUNCTION_LO = 0x3e,
    CUDA_FUNCTION_HI = 0x3f,
    CUDA_CALL_ABS = 0x4b,
};

static bool runtime_import(const char* name, uint64_t* target) {
    static const struct {
        const char* name;
        B200DeviceCall call;
    } imports[] = {
        {"cudaGraphLaunch", B200_GRAPH_LAUNCH},
        {"__cudaCDP2GetParameterBufferV2", B200_GET_PARAMETERS},
        {"__cudaCDP2LaunchDeviceV2", B200_LAUNCH_CHILD},
        {"__cudaCDP2GetLastError", B200_GET_LAST_ERROR},
        {"__cudaCDP2StreamCreateWithFlags", B200_STREAM_CREATE},
        {"__cudaCDP2StreamDestroy", B200_STREAM_DESTROY},
        {"__cuda_syscall_cnpv2GetParameterBufferV2", B200_GET_PARAMETERS},
        {"__cuda_syscall_cnpv2LaunchDeviceV2", B200_LAUNCH_CHILD},
        {"__cuda_syscall_cnpv2GetLastError", B200_GET_LAST_ERROR},
        {"__cuda_syscall_cnpv2SetLastError", B200_SET_LAST_ERROR},
        {"__cuda_syscall_cnpv2StreamCreate", B200_STREAM_CREATE},
        {"__cuda_syscall_cnpv2StreamDestroy", B200_STREAM_DESTROY},
    };
    for (unsigned i = 0; i < ARRAY_SIZE(imports); ++i) {
        if (!strcmp(name, imports[i].name)) {
            *target = B200_IMPORT_BASE + imports[i].call * B200_INSN_BYTES;
            return true;
        }
    }
    return false;
}

static bool relocation_value(const Image* m, const B200Link* link, const uint8_t* sym,
                             unsigned kind, int64_t addend, uint64_t* value) {
    unsigned index = lduw_le_p(sym + 6);
    if (ELF64_ST_TYPE(sym[4]) != STT_FUNC) {
        if (kind == CUDA_CALL_ABS || kind == CUDA_FUNCTION_LO || kind == CUDA_FUNCTION_HI ||
            kind == CUDA_FUNCTION64 || !global_offset(m, sym, addend, value)) {
            return false;
        }
        *value += link->storage;
        return true;
    }
    const char* name = symbol_name(m, sym);
    if (!name) {
        return false;
    }
    if (!index && !addend && kind == CUDA_ABS64) {
        if (!strcmp(name, "__assertfail")) {
            *value = B200_ASSERT_TRAP;
        } else if (!strcmp(name, "vprintf")) {
            *value = B200_VPRINTF_TRAP;
        } else {
            return false;
        }
        return true;
    }
    if (!link->code) {
        return false;
    }
    if (kind == CUDA_CALL_ABS && !addend && runtime_import(name, value)) {
        return true;
    }
    if (!index || index >= m->count || !(ldq_le_p(header(m, index) + 8) & SHF_EXECINSTR)) {
        return false;
    }
    Section text = section(m, index);
    uint64_t offset;
    if (__builtin_add_overflow(ldq_le_p(sym + 8), addend, &offset) ||
        offset >= text.size || offset % B200_INSN_BYTES) {
        return false;
    }
    *value = link->image + text.offset + offset;
    return true;
}

/* Linking patches only the host-owned text. Keep the ELF headers, symbols
 * and relocation records immutable throughout the walk. */
static bool linkable_text(const Image* m, const Section* text) {
    uint64_t start = text->offset, end = start + text->size;
    if (start < sizeof(Elf64_Ehdr) || (start | end) % B200_INSN_BYTES ||
        (start < m->table + m->count * sizeof(Elf64_Shdr) && m->table < end)) {
        return false;
    }
    for (unsigned i = 1; i < m->count; i++) {
        if (i == text->index || ldl_le_p(header(m, i) + 4) == SHT_NOBITS) {
            continue;
        }
        Section other = section(m, i);
        if (other.size && other.offset < end && start < other.offset + other.size) {
            return false;
        }
    }
    return true;
}

static bool patch_instruction(uint8_t* insn, unsigned kind, uint64_t value) {
    enum { MOV = 0x802,
           UMOV = 0x882,
           CALL_ABS = 0x943 };
    unsigned opcode = lduw_le_p(insn) & 0xfff;
    if (kind == CUDA_CALL_ABS) {
        if (opcode != CALL_ABS || value % B200_INSN_BYTES || value >> 57) {
            return false;
        }
        /* Inverse of branch_address() in sass.c. Preserve predicate and
         * control fields when inserting the three address fragments. */
        uint64_t lo = deposit64(ldq_le_p(insn), 16, 8, value >> 2);
        stq_le_p(insn, deposit64(lo, 34, 30, value >> 10));
        stq_le_p(insn + 8, deposit64(ldq_le_p(insn + 8), 0, 17, value >> 40));
        return true;
    }
    if (opcode != MOV && opcode != UMOV) {
        return false;
    }
    switch (kind) {
    case CUDA_IMM_LO:
    case CUDA_FUNCTION_LO:
        stl_le_p(insn + 4, value);
        return true;
    case CUDA_IMM_HI:
    case CUDA_FUNCTION_HI:
        stl_le_p(insn + 4, value >> 32);
        return true;
    default:
        return false;
    }
}

bool b200_image_link(const Image* m, const B200Link* link) {
    uint8_t* out = link->data;
    if ((link->storage & 255) || link->storage > UINT64_MAX - m->storage_bytes) {
        return false;
    }
    if (out && m->storage_bytes) {
        memset(out, 0, m->storage_bytes);
        memcpy(out, m->data + m->pointers.offset, m->pointers.size);
        memcpy(out + m->constants_offset, m->data + m->constants.offset, m->constants.size);
        memcpy(out + m->init_offset, m->data + m->initialized.offset, m->initialized.size);
    }
    for (unsigned i = 1; i < m->count; i++) {
        const uint8_t* sh = header(m, i);
        unsigned type = ldl_le_p(sh + 4);
        if (type != SHT_RELA && type != SHT_REL) {
            continue;
        }
        Section rel = section(m, i);
        unsigned target = ldl_le_p(sh + 44);
        if (!rel.size || !target || !(ldq_le_p(header(m, target) + 8) & SHF_ALLOC)) {
            continue;
        }
        unsigned stride = type == SHT_RELA ? sizeof(Elf64_Rela) : sizeof(Elf64_Rel);
        if (!m->symbols.index || ldl_le_p(sh + 40) != m->symbols.index ||
            ldq_le_p(sh + 56) != stride || rel.size % stride) {
            return false;
        }
        bool text = ldq_le_p(header(m, target) + 8) & SHF_EXECINSTR;
        uint64_t base, size;
        if (text) {
            if (!link->code || type != SHT_RELA || ldl_le_p(header(m, target) + 4) != SHT_PROGBITS) {
                return false;
            }
            Section sec = section(m, target);
            if (!linkable_text(m, &sec)) {
                return false;
            }
            base = sec.offset;
            size = sec.size;
        } else if (target == m->globals.index || !storage_section(m, target, &base, &size)) {
            return false;
        }
        for (unsigned j = 0; j < rel.size; j += stride) {
            const uint8_t* r = m->data + rel.offset + j;
            uint64_t off = ldq_le_p(r), value;
            unsigned kind = ldl_le_p(r + 8);
            const uint8_t* sym = symbol(m, ldl_le_p(r + 12));
            unsigned width = text ? B200_INSN_BYTES : sizeof(uint64_t);
            if (!sym || off > size || width > size - off || (text && off % width)) {
                return false;
            }
            int64_t addend = type == SHT_RELA ? ldq_le_p(r + 16) : ldq_le_p(m->data + section(m, target).offset + off);
            if (!relocation_value(m, link, sym, kind, addend, &value)) {
                return false;
            }
            if (text) {
                if (!patch_instruction(link->code + base + off, kind, value)) {
                    return false;
                }
            } else if (kind != CUDA_ABS64 && kind != CUDA_GLOBAL64 && kind != CUDA_FUNCTION64) {
                return false;
            } else if (out) {
                stq_le_p(out + base + off, value);
            }
        }
    }
    return true;
}

const char* b200_entry_at(const Image* m, uint64_t offset) {
    for (unsigned i = 1; i < m->count; i++) {
        if (section(m, i).offset == offset && (ldq_le_p(header(m, i) + 8) & SHF_EXECINSTR)) {
            return b200_entry_name(m, i);
        }
    }
    return NULL;
}

/* For CUDA text sections the low 24 bits of sh_info identify the
 * function symbol. The upper byte is register metadata. */
static unsigned text_symbol(const Image* m, unsigned index) {
    return extract32(ldl_le_p(header(m, index) + 44), 0, 24);
}

const char* b200_entry_name(const Image* m, unsigned index) {
    if (!index || index >= m->count) {
        return NULL;
    }
    const char* name = section_name(m, index);
    if (strncmp(name, ".text.", 6) || !name[6]) {
        return NULL;
    }
    /* Linked modules can carry private runtime functions as separate text
     * sections. Only an entry point has the CUDA entry flag on its symbol. */
    enum { CUDA_ENTRY = 0x10 };
    unsigned id = text_symbol(m, index);
    const uint8_t* sym = symbol(m, id);
    if (sym && ELF64_ST_TYPE(sym[4]) == STT_FUNC && lduw_le_p(sym + 6) == index && !(sym[5] & CUDA_ENTRY)) {
        return NULL;
    }
    return name + 6;
}

/* CUDA .nv.info records consist of a 4-byte header and an optional payload. */
static bool metadata(const Image* m, Section sec, unsigned symbol_id, B200Kernel* k) {
    const uint8_t* p = m->data + sec.offset;
    unsigned left = sec.size;
    while (left) {
        if (left < 4 || !p[0] || p[0] > 4) {
            return false;
        }
        unsigned n = p[0] == 4 ? lduw_le_p(p + 2) : 0;
        if (n > left - 4) {
            return false;
        }
        if (sec.index == m->info.index) {
            if ((p[1] == 0x11 || p[1] == 0x12) && n == 8 && ldl_le_p(p + 4) == symbol_id) {
                k->stack = MAX(k->stack, ldl_le_p(p + 8));
            }
        } else if (p[1] == 0x0a) { /* EIATTR_PARAM_CBANK */
            if (n != 8 || k->param_base) {
                return false;
            }
            k->param_base = lduw_le_p(p + 8);
            k->param_bytes = lduw_le_p(p + 10);
            if (k->param_base < 0x380 ||
                k->param_base + k->param_bytes > k->bank[0].size) {
                return false;
            }
        } else if (p[1] == 0x17) { /* EIATTR_KPARAM_INFO */
            if (n != 12 || k->count == UINT16_MAX) {
                return false;
            }
            k->count++;
        } else if (p[1] == 0x05 || p[1] == 0x10 || p[1] == 0x3d) {
            /* .maxntid, .reqntid and .reqnctapercluster share one layout. */
            bool cluster = p[1] == 0x3d;
            if (n != 12 || (cluster && (k->max_cluster || k->cluster[0]))) {
                return false;
            }
            uint32_t* dims = cluster ? k->cluster : p[1] == 0x10 ? k->required
                                                                 : k->maximum;
            for (unsigned i = 0; i < 3; i++) {
                dims[i] = ldl_le_p(p + 4 + 4 * i);
                if (cluster && !dims[i]) {
                    return false;
                }
            }
        } else if (p[1] == 0x3e) { /* .explicitcluster */
            if (p[0] != 1) {
                return false;
            }
            k->explicit_cluster = true;
        } else if (p[1] == 0x3f) { /* .maxclusterrank */
            if (n != 4 || k->max_cluster || k->cluster[0] || !ldl_le_p(p + 4)) {
                return false;
            }
            k->max_cluster = ldl_le_p(p + 4);
        }
        p += 4 + n;
        left -= 4 + n;
    }
    return true;
}

static bool parameters(const Image* m, Section info, B200Kernel* k) {
    if (!k->count) {
        return !k->param_bytes;
    }
    k->params = calloc(k->count, sizeof(*k->params));
    if (!k->params) {
        return false;
    }
    const uint8_t *p = m->data + info.offset, *end = p + info.size;
    while (p < end) {
        if (p[1] == 0x17) {
            unsigned id = lduw_le_p(p + 8), off = lduw_le_p(p + 10);
            unsigned size = (uint32_t)ldl_le_p(p + 12) >> 18;
            if (id >= k->count || !size || off + size > k->param_bytes || k->params[id].size) {
                free(k->params);
                k->params = NULL;
                return false;
            }
            k->params[id] = (B200Param){off, size};
        }
        p += 4 + (p[0] == 4 ? lduw_le_p(p + 2) : 0);
    }
    return true;
}

bool b200_kernel_open(const Image* m, const char* name, B200Kernel* k) {
    Section info = {0};
    *k = (B200Kernel){.name = name};
    for (unsigned i = 1; i < m->count; i++) {
        const char* str = section_name(m, i);
        Section* dst;
        if (!strncmp(str, ".text.", 6) && !strcmp(str + 6, name)) {
            dst = &k->text;
        } else if (!strncmp(str, ".nv.info.", 9) && !strcmp(str + 9, name)) {
            dst = &info;
        } else if (!strncmp(str, ".nv.shared.", 11) && !strcmp(str + 11, name)) {
            if (ldl_le_p(header(m, i) + 4) != SHT_NOBITS) {
                return false;
            }
            k->shared = section(m, i).size;
            continue;
        } else if (!strncmp(str, ".nv.constant", 12) && str[12] >= '0' &&
                   str[12] < '0' + MAX_CB &&
                   (!str[13] || (str[13] == '.' && !strcmp(str + 14, name)))) {
            dst = &k->bank[str[12] - '0'];
        } else {
            continue;
        }
        if (dst->index || ldl_le_p(header(m, i) + 4) == SHT_NOBITS) {
            return false;
        }
        *dst = section(m, i);
    }
    /* SM100 .nv.shared.<kernel> includes the ABI prefix. A kernel
     * without a shared section can still query it or use a barrier. */
    k->shared = MAX(k->shared, SM100_RESERVED_SHARED);
    if (!k->text.size || ((k->text.size | k->text.offset) & 15) || !info.size ||
        !(ldq_le_p(header(m, k->text.index) + 8) & SHF_EXECINSTR) ||
        k->bank[0].size < 0x380 || k->bank[0].size > 65536 ||
        k->shared > AEMU_B200_MAX_SHARED) {
        return false;
    }
    if (m->constants.index && k->bank[3].index == m->constants.index) {
        k->storage_bank[3] = m->constants_offset + 1;
    }
    if (m->pointers.index && k->bank[4].index == m->pointers.index) {
        k->storage_bank[4] = 1;
    }
    unsigned id = text_symbol(m, k->text.index);
    return metadata(m, info, id, k) && metadata(m, m->info, id, k) && parameters(m, info, k);
}

/* Both direct frontends supply CTA counts. Resolve static and dynamic
 * cluster dimensions once, before a host graph can capture the shape. */
bool b200_cubin_clusters(const B200Kernel* k, GridShape* shape) {
    if (k->cluster[0]) {
        if (shape->explicit_cluster && memcmp(shape->cluster, k->cluster, sizeof(k->cluster))) {
            return false;
        }
        memcpy(shape->cluster, k->cluster, sizeof(k->cluster));
        shape->explicit_cluster = true;
    }
    if (!shape->explicit_cluster) {
        shape->cluster[0] = shape->cluster[1] = shape->cluster[2] = 1;
        return !k->explicit_cluster;
    }
    unsigned limit = k->max_cluster ? k->max_cluster : MAX_CLUSTER_CTAS;
    for (unsigned i = 0; i < 3; i++) {
        unsigned n = shape->cluster[i];
        if (!n || n > limit || shape->dim[i] % n) {
            return false;
        }
        shape->dim[i] /= n;
        limit /= n;
    }
    return true;
}

bool b200_kernel_layout(const B200Kernel* k, const GridShape* shape, unsigned shared,
                        unsigned* allocated) {
    const uint32_t* block = shape->block;
    /* PTX .maxntid constrains the product. Only .reqntid fixes the shape. */
    if (k->maximum[0] && (uint64_t)block[0] * block[1] * block[2] >
                             (uint64_t)k->maximum[0] * k->maximum[1] * k->maximum[2]) {
        return false;
    }
    if (shared > AEMU_B200_MAX_SHARED - k->shared) {
        return false;
    }
    for (unsigned i = 0; i < 3; i++) {
        if (k->required[i] && block[i] != k->required[i]) {
            return false;
        }
    }
    *allocated = ROUND_UP(k->shared + shared, QMD50_SHARED_UNIT);
    return true;
}

bool b200_bind_kernel(B200* s, const B200Kernel* k, uint64_t image, uint64_t storage,
                      const GridShape* shape, uint32_t shared,
                      uint64_t param_addr, const void* params, size_t bytes) {
    unsigned allocated;
    if (bytes != k->param_bytes || (bytes && !params) ||
        !b200_kernel_layout(k, shape, shared, &allocated)) {
        return false;
    }
    const uint8_t* src = b200_map(s, image + k->bank[0].offset, k->bank[0].size, DMA_READ);
    if (!src) {
        return false;
    }
    Grid* g = &s->grid;
    /* Match QMD v5 allocation granularity. A half-word atomic at the
     * end of a section can use a compiler-generated 32-bit CAS loop. */
    *g = (Grid){.shape = *shape, .entry = image + k->text.offset, .code_size = k->text.size, .shared_size = allocated, .local_high = k->stack};
    for (unsigned i = 1; i < MAX_CB; i++) {
        uint64_t addr = storage && k->storage_bank[i] ? storage + k->storage_bank[i] - 1 : image + k->bank[i].offset;
        g->bank[i] = (ConstantBank){addr, k->bank[i].size};
    }
    g->bank[0].size = k->bank[0].size;
    memcpy(s->constants, src, k->bank[0].size);
    /* Only direct launches synthesize CB0. The driver provides its own
     * bank for native QMDs. Keep the exact request separate from the
     * rounded footprint used for scheduling and SR_SMEMSZ. */
    stl_le_p(s->constants + 0x16c, SM100_RESERVED_SHARED);
    stl_le_p(s->constants + 0x278, 0x160); /* end of system scratch */
    stl_le_p(s->constants + 0x2ac, shared);
    stl_le_p(s->constants + 0x2bc, g->shared_size);
    stl_le_p(s->constants + 0x2d0, GB100_SMS);
    /* SM100 generic local pointers add the stack offset to CB0's local
     * window. The private stack grows down in the upper 24-bit region. */
    stq_le_p(s->constants + 0x2f8, s->context.local_window);
    /* Taking the address of a grid-constant argument, such as a TMA
     * descriptor, yields a global pointer into the parameter buffer. */
    stq_le_p(s->constants + 0x348, param_addr);
    stq_le_p(s->constants + 0x350, param_addr + bytes);
    stl_le_p(s->constants + 0x37c, B200_LOCAL_WINDOW_SIZE);
    if (bytes) {
        memcpy(s->constants + k->param_base, params, bytes);
    }
    return true;
}

/* R580 primary cluster parameter table. The ordinary grid dimensions
 * in CB0 count blocks. Cluster indexing uses the shape and reciprocals
 * below to turn a block ID into a cluster ID. */
void b200_cubin_geometry(B200* s) {
    Grid* g = &s->grid;
    /* A captured graph can dispatch the same kernel many times. Assign
     * one ID per direct dispatch, shared by every CTA and scheduler slice. */
    stq_le_p(s->constants + 0x140, ++s->context.cubin_launches);
    for (unsigned i = 0; i < 3; i++) {
        unsigned blocks = g->shape.cluster[i];
        float reciprocal = 1.0f / blocks;
        uint32_t bits;
        memcpy(&bits, &reciprocal, sizeof(bits));
        stl_le_p(s->constants + 0x2a0 + i * 4, blocks);
        stl_le_p(s->constants + 0x2b0 + i * 4, bits);
        stl_le_p(s->constants + 0x2c0 + i * 4, g->shape.dim[i]);
        stl_le_p(s->constants + 0x360 + i * 4, g->shape.block[i]);
        stl_le_p(s->constants + 0x370 + i * 4, g->shape.dim[i] * blocks);
    }
    stl_le_p(s->constants + 0x2cc, g->shape.ctas);
    stl_le_p(s->constants + 0x36c, g->shape.explicit_cluster);
}

bool b200_load_cubin(B200* s, uint64_t descriptor) {
    AemuB200Launch desc;
    const uint8_t* p = b200_map(s, descriptor, sizeof(desc), DMA_READ);
    if (!p) {
        return false;
    }
    memcpy(&desc, p, sizeof(desc));
    uint64_t image = ldq_le_p(&desc.image);
    uint32_t bytes = ldl_le_p(&desc.image_bytes), arg_bytes = ldl_le_p(&desc.param_bytes);
    Image m;
    if (!bytes || bytes > B200_MAX_IMAGE || (image & 15)) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, bytes, image);
    }
    p = b200_map(s, image, bytes, DMA_READ);
    if (!p) {
        return false;
    }
    if (!b200_image_open(&m, p, bytes)) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, bytes, image);
    }
    const char* name = desc.name;
    uint64_t storage = 0;
    if (s->mode == AEMU_B200_MODULE) {
        name = b200_entry_name(&m, ldl_le_p(&desc.module.section));
        storage = (uint32_t)ldl_le_p(&desc.module.storage_lo) |
                  (uint64_t)ldl_le_p(&desc.module.storage_hi) << 32;
        if (!name || m.storage_bytes > ldl_le_p(&desc.module.storage_bytes) ||
            (m.storage_bytes && (!storage || (storage & 255) ||
                                 storage > UINT64_MAX - m.storage_bytes ||
                                 (storage < image + bytes && image < storage + m.storage_bytes)))) {
            return fault(s, AEMU_ACCEL_BAD_COMMAND, bytes, image);
        }
        uint8_t* out = NULL;
        if (ldl_le_p(&desc.module.initialize) && m.storage_bytes) {
            out = b200_map(s, storage, m.storage_bytes, DMA_WRITE);
            if (!out) {
                return false;
            }
        }
        if (!b200_image_link(&m, &(B200Link){.storage = storage, .data = out})) {
            return fault(s, AEMU_ACCEL_BAD_COMMAND, bytes, image);
        }
    } else if (m.relocations || !name[0] || !memchr(name, 0, sizeof(desc.name))) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, bytes, image);
    }
    B200Kernel k;
    if (!b200_kernel_open(&m, name, &k)) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, bytes, image);
    }
    GridShape shape = {0};
    for (unsigned i = 0; i < 3; i++) {
        shape.dim[i] = ldl_le_p(&desc.grid[i]);
        shape.block[i] = ldl_le_p(&desc.block[i]);
    }
    uint64_t param_addr = ldq_le_p(&desc.params);
    p = arg_bytes ? b200_map(s, param_addr, arg_bytes, DMA_READ) : NULL;
    bool ok = b200_cubin_clusters(&k, &shape) &&
              b200_bind_kernel(s, &k, image, storage, &shape, ldl_le_p(&desc.dynamic_shared),
                               param_addr, p, arg_bytes);
    free(k.params);
    if (!ok && s->parent.cmd.status != AEMU_ACCEL_FAULT) {
        return fault(s, AEMU_ACCEL_BAD_COMMAND, arg_bytes, image);
    }
    return ok;
}
