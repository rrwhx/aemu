/* Single-threaded qcow2 v2/v3 backend. Format reference: QEMU's
 * docs/interop/qcow2.rst. Metadata and offsets in the file are big endian.
 * All writes are synchronous with respect to the next guest request. */
#define _FILE_OFFSET_BITS 64
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "driver.h"
#include <zlib.h>
#ifdef HAVE_LIBZSTD
#include <zstd.h>
#endif

enum {
    DIRTY = 1,
    COMPRESSION_TYPE = 8,
    EXTENDED = 16,
    COMPRESSION_ZSTD = 1,
    EXT_BACKING_FORMAT = 0xe2792aca,
    EXT_BITMAPS = 0x23852875,
    MAX_L1_BYTES = 32 << 20,
    MAX_REF_BYTES = 8 << 20,
    MAX_SNAPSHOTS = 65536,
};

#define COPIED (UINT64_C(1) << 63)
#define COMPRESSED (UINT64_C(1) << 62)
#define OFFSET UINT64_C(0x00fffffffffffe00)
#define ZERO UINT64_C(1)
#define ALL_DATA UINT64_C(0xffffffff)
#define ALL_ZERO (ALL_DATA << 32)

typedef struct Qcow2 {
    int fd;
    unsigned version, bits, cluster, entry_size, l2_entries;
    uint64_t features; /* Validated incompatible features, excluding the transient dirty bit. */
    uint64_t l1_offset, ref_offset;
    uint32_t l1_count, ref_count;
    uint64_t *l1, *refs;
    unsigned ref_bits, refs_per_block;
    uint64_t bytes; /* physical file length, independent of guest capacity */
    uint64_t free_hint;
    uint64_t l2_cached, ref_cached, compressed_cached;
    uint8_t *l2, *ref, *scratch, *packed;
    bool dirty, failed;
} Qcow2;

typedef struct Mapping {
    uint64_t descriptor;
    uint64_t bitmap; /* For ordinary entries, synthesized as all or nothing. */
} Mapping;

static bool fail(int error) {
    errno = error;
    return false;
}

static bool aligned(Qcow2* s, uint64_t offset) {
    return !(offset & (s->cluster - 1));
}

static bool in_file(Qcow2* s, uint64_t offset, uint64_t bytes) {
    return offset <= s->bytes && bytes <= s->bytes - offset;
}

static uint64_t clusters(Qcow2* s, uint64_t bytes) {
    return DIV_ROUND_UP(bytes, s->cluster);
}

static bool read_at(Qcow2* s, uint64_t offset, void* buffer, size_t bytes) {
    if (!in_file(s, offset, bytes)) {
        return fail(EINVAL);
    }
    return block_file_io(s->fd, buffer, offset, bytes, false);
}

static bool write_at(Qcow2* s, uint64_t offset, void* buffer, size_t bytes) {
    if (!block_file_io(s->fd, buffer, offset, bytes, true)) {
        s->failed = true;
        return false;
    }
    s->bytes = MAX(s->bytes, offset + bytes);
    return true;
}

static bool write_entry(Qcow2* s, uint64_t offset, uint64_t value) {
    uint64_t be = cpu_to_be64(value);
    return write_at(s, offset, &be, sizeof(be));
}

static bool load_table(Qcow2* s, uint64_t offset, unsigned entries, uint64_t** table) {
    size_t length = (size_t)entries * 8;
    if (!offset || !aligned(s, offset) || !in_file(s, offset, length)) {
        return fail(EINVAL);
    }
    uint64_t* data = malloc(length);
    if (!data || !read_at(s, offset, data, length)) {
        free(data);
        return false;
    }
    for (unsigned i = 0; i < entries; i++) {
        data[i] = be64_to_cpu(data[i]);
    }
    *table = data;
    return true;
}

static bool load_cluster(Qcow2* s, uint64_t offset, uint64_t* cached, uint8_t* buf) {
    if (offset && offset == *cached) {
        return true;
    }
    *cached = 0;
    if (!offset || !read_at(s, offset, buf, s->cluster)) {
        return false;
    }
    *cached = offset;
    return true;
}

static uint64_t get_ref(Qcow2* s, unsigned index) {
    unsigned bits = s->ref_bits;
    if (bits < 8) {
        unsigned bit = index * bits;
        return (s->ref[bit / 8] >> (bit % 8)) & ((1u << bits) - 1);
    }
    return ldn_be_p(s->ref + index * (bits / 8), bits / 8);
}

static void set_ref(Qcow2* s, unsigned index, uint64_t count) {
    unsigned bits = s->ref_bits;
    if (bits < 8) {
        unsigned bit = index * bits;
        unsigned mask = ((1u << bits) - 1) << (bit % 8);
        uint8_t* byte = &s->ref[bit / 8];
        *byte = (*byte & ~mask) | (count << (bit % 8));
    } else {
        stn_be_p(s->ref + index * (bits / 8), bits / 8, count);
    }
}

static Mapping mapping(Qcow2* s, unsigned index) {
    uint8_t* p = s->l2 + index * s->entry_size;
    uint64_t entry = ldq_be_p(p);
    uint64_t bitmap = s->entry_size == 16 ? ldq_be_p(p + 8) : entry & COMPRESSED ? 0
                                                          : entry & ZERO         ? ALL_ZERO
                                                          : entry & OFFSET       ? ALL_DATA
                                                                                 : 0;
    return (Mapping){entry, bitmap};
}

/* Compressed payloads can start in the middle of a sector. They own
 * references to every host cluster spanned by the encoded sector range. */
static size_t compressed_span(Qcow2* s, uint64_t entry, uint64_t* offset) {
    unsigned shift = 62 - (s->bits - 8);
    *offset = entry & ((UINT64_C(1) << shift) - 1);
    size_t sectors = ((entry & (COMPRESSED - 1)) >> shift) + 1;
    return sectors * 512 - (*offset & 511);
}

/* Opening an image checks the complete active and snapshot mappings against
 * the reference table before any guest can modify it. This temporary index
 * also catches data pointers aliasing metadata and shared clusters marked
 * private. A host cluster only has one role, even when multiply referenced. */
enum { META = 1,
       L2 = 2,
       DATA = 3,
       PACKED = 4 };
enum { REF_COUNT_MASK = (1u << 27) - 1,
       EXCLUSIVE = 1u << 27,
       ROLE_SHIFT = 28 };

static bool record(Qcow2* s, uint32_t* seen, unsigned role, uint64_t start, uint64_t bytes,
                   bool exclusive) {
    if (!bytes || !in_file(s, start, bytes)) {
        return fail(EINVAL);
    }
    uint64_t end = clusters(s, start + bytes);
    for (uint64_t i = start >> s->bits; i < end; i++) {
        if (!s->refs[i / s->refs_per_block]) {
            return fail(EINVAL);
        }
        uint32_t old = seen[i];
        if (old && ((old >> ROLE_SHIFT) != role || role == META || exclusive ||
                    (old & EXCLUSIVE) || (old & REF_COUNT_MASK) == REF_COUNT_MASK)) {
            return fail(EINVAL);
        }
        seen[i] = old ? old + 1 : (role << ROLE_SHIFT) | (exclusive ? EXCLUSIVE : 0) | 1;
    }
    return true;
}

static bool scan_l1(Qcow2* s, uint32_t* seen, const uint64_t* table, unsigned count,
                    bool active) {
    for (unsigned i = 0; i < count; i++) {
        uint64_t entry = table[i];
        if (!entry) {
            continue;
        }
        uint64_t pos = entry & OFFSET;
        if ((entry & ~(OFFSET | COPIED)) || !pos || !aligned(s, pos) ||
            !record(s, seen, L2, pos, s->cluster, active && (entry & COPIED)) ||
            !load_cluster(s, pos, &s->l2_cached, s->l2)) {
            return fail(EINVAL);
        }
        for (unsigned j = 0; j < s->l2_entries; j++) {
            Mapping m = mapping(s, j);
            uint64_t desc = m.descriptor, off;
            if (desc & COMPRESSED) {
                size_t size = compressed_span(s, desc, &off);
                if ((desc & COPIED) || m.bitmap || (off >> 56) ||
                    !record(s, seen, PACKED, off, size, false)) {
                    return fail(EINVAL);
                }
                continue;
            }
            off = desc & OFFSET;
            if ((desc & ~(OFFSET | COPIED | ZERO)) || !aligned(s, off) ||
                ((desc & ZERO) && (s->version == 2 || s->entry_size == 16)) ||
                ((uint32_t)m.bitmap & (m.bitmap >> 32)) ||
                (!off && ((uint32_t)m.bitmap || (desc & COPIED)))) {
                return fail(EINVAL);
            }
            /* An extended mapping at EOF only needs physical bytes
             * through its last allocated subcluster. */
            uint32_t map = m.bitmap;
            uint64_t span = map ? (32 - __builtin_clz(map)) * (s->cluster / 32) : 1;
            if (off && !record(s, seen, DATA, off, span, active && (desc & COPIED))) {
                return false;
            }
        }
    }
    return true;
}

static bool scan_snapshots(Qcow2* s, uint32_t* seen, uint64_t start, uint32_t count) {
    if (count > MAX_SNAPSHOTS || !aligned(s, start)) {
        return fail(EINVAL);
    }
    uint64_t pos = start;
    for (unsigned i = 0; i < count; i++) {
        uint8_t h[40];
        if (!read_at(s, pos, h, sizeof(h))) {
            return false;
        }
        uint64_t l1_offset = ldq_be_p(h);
        uint32_t n = ldl_be_p(h + 8);
        uint64_t* l1;
        if (n > MAX_L1_BYTES / 8 || !record(s, seen, META, l1_offset, 8ull * n, false) ||
            !load_table(s, l1_offset, n, &l1)) {
            return fail(EINVAL);
        }
        bool ok = scan_l1(s, seen, l1, n, false);
        free(l1);
        if (!ok) {
            return false;
        }
        uint64_t length = sizeof(h) + (uint64_t)lduw_be_p(h + 12) +
                          lduw_be_p(h + 14) + ldl_be_p(h + 36);
        if (!in_file(s, pos, length)) {
            return fail(EINVAL);
        }
        pos += i + 1 == count ? length : (length + 7) & ~UINT64_C(7);
    }
    return !count || record(s, seen, META, start, pos - start, false);
}

static bool validate(Qcow2* s, uint32_t snapshots, uint64_t snapshot_offset) {
    uint64_t count = clusters(s, s->bytes);
    if (count > SIZE_MAX / sizeof(uint32_t) || count > (uint64_t)s->ref_count * s->refs_per_block) {
        return fail(EFBIG);
    }
    uint32_t* seen = calloc(count, sizeof(*seen));
    if (!seen) {
        return false;
    }
    bool ok = false;
    s->free_hint = UINT64_MAX;
    if (!record(s, seen, META, 0, s->cluster, false) ||
        !record(s, seen, META, s->ref_offset, 8ull * s->ref_count, false) ||
        !record(s, seen, META, s->l1_offset, 8ull * s->l1_count, false)) {
        goto out;
    }
    for (unsigned i = 0; i < s->ref_count; i++) {
        uint64_t pos = s->refs[i];
        if (pos && (!aligned(s, pos) || !record(s, seen, META, pos, s->cluster, false))) {
            errno = EINVAL;
            goto out;
        }
    }
    if (!scan_l1(s, seen, s->l1, s->l1_count, true) ||
        !scan_snapshots(s, seen, snapshot_offset, snapshots)) {
        goto out;
    }
    for (unsigned i = 0; i < s->ref_count; i++) {
        uint64_t base = (uint64_t)i * s->refs_per_block;
        if (s->refs[i] && !load_cluster(s, s->refs[i], &s->ref_cached, s->ref)) {
            goto out;
        }
        if (!s->refs[i]) {
            continue;
        }
        for (unsigned j = 0; j < s->refs_per_block; j++) {
            uint32_t actual = base + j < count ? seen[base + j] & REF_COUNT_MASK : 0;
            uint64_t stored = get_ref(s, j);
            if (actual != stored) {
                errno = EINVAL;
                goto out;
            }
            if (!stored && base + j < count) {
                s->free_hint = MIN(s->free_hint, base + j);
            }
        }
    }
    ok = true;
out:
    free(seen);
    return ok;
}

static bool extensions(Qcow2* s, uint32_t pos, uint64_t backing_offset,
                       unsigned backing_len, BackingFile* backing) {
    if (!read_at(s, 0, s->scratch, s->cluster)) {
        return false;
    }
    unsigned end = s->cluster;
    if (backing_offset) {
        if (!backing_len || backing_len >= sizeof(backing->name) || backing_offset < pos ||
            backing_offset > end || backing_len > end - backing_offset ||
            memchr(s->scratch + backing_offset, 0, backing_len)) {
            return fail(EINVAL);
        }
        end = backing_offset;
        memcpy(backing->name, s->scratch + backing_offset, backing_len);
        backing->name[backing_len] = 0;
    }
    while (end - pos >= 8) {
        uint32_t type = ldl_be_p(s->scratch + pos);
        uint32_t size = ldl_be_p(s->scratch + pos + 4);
        if (!type) {
            return true;
        }
        pos += 8;
        uint8_t* data = s->scratch + pos;
        if (size > end - pos || ((size + 7) & ~7u) > end - pos) {
            return fail(EINVAL);
        }
        if (type == EXT_BACKING_FORMAT) {
            if (backing->format != BLOCK_AUTO) {
                return fail(EINVAL);
            }
            if (size == 3 && !memcmp(data, "raw", 3)) {
                backing->format = BLOCK_RAW;
            } else if (size == 5 && !memcmp(data, "qcow2", 5)) {
                backing->format = BLOCK_QCOW2;
            } else {
                return fail(ENOTSUP);
            }
        } else if (type == EXT_BITMAPS) {
            return fail(ENOTSUP);
        }
        pos += (size + 7) & ~7u;
    }
    return true;
}

bool qcow2_open(BlockBackend* b, BackingFile* backing) {
    Qcow2* s = calloc(1, sizeof(*s));
    if (!s) {
        return false;
    }
    b->opaque = s;
    s->fd = b->fd;
    s->bytes = b->length;
    uint8_t h[112];
    if (!read_at(s, 0, h, sizeof(h)) || ldl_be_p(h) != QCOW_MAGIC) {
        return fail(EINVAL);
    }
    s->version = ldl_be_p(h + 4);
    s->bits = ldl_be_p(h + 20);
    if (s->version != 2 && s->version != 3) {
        return fail(ENOTSUP);
    }
    uint64_t features = s->version == 3 ? ldq_be_p(h + 72) : 0;
    uint32_t order = s->version == 3 ? ldl_be_p(h + 96) : 4;
    uint32_t header_len = s->version == 3 ? ldl_be_p(h + 100) : 72;
    unsigned compression = header_len > 104 ? h[104] : 0;
    if ((features & ~(uint64_t)(COMPRESSION_TYPE | EXTENDED)) || ldl_be_p(h + 32) ||
        (s->version == 3 && ldq_be_p(h + 88)) || compression > COMPRESSION_ZSTD) {
        return fail(ENOTSUP);
    }
    if (!!(features & COMPRESSION_TYPE) != !!compression ||
        s->bits < ((features & EXTENDED) ? 14 : 9) || s->bits > 21 || order > 6 ||
        (s->version == 3 && header_len < 104) || (header_len & 7)) {
        return fail(EINVAL);
    }
#ifndef HAVE_LIBZSTD
    if (compression == COMPRESSION_ZSTD) {
        return fail(ENOTSUP);
    }
#endif
    s->features = features;
    s->cluster = 1u << s->bits;
    s->entry_size = (features & EXTENDED) ? 16 : 8;
    s->l2_entries = s->cluster / s->entry_size;
    s->ref_bits = 1u << order;
    s->refs_per_block = s->cluster * 8 / s->ref_bits;
    s->l1_count = ldl_be_p(h + 36);
    s->l1_offset = ldq_be_p(h + 40);
    s->ref_offset = ldq_be_p(h + 48);
    uint32_t ref_clusters = ldl_be_p(h + 56);
    uint64_t length = ldq_be_p(h + 24);
    if (header_len > s->cluster || !length || s->l1_count > MAX_L1_BYTES / 8 ||
        length > (uint64_t)s->l1_count * s->l2_entries * s->cluster ||
        !ref_clusters || ref_clusters > MAX_REF_BYTES / s->cluster) {
        return fail(EINVAL);
    }
    s->ref_count = ref_clusters * (s->cluster / 8);
    s->scratch = malloc(s->cluster);
    s->l2 = malloc(s->cluster);
    s->ref = malloc(s->cluster);
    if (!s->scratch || !s->l2 || !s->ref ||
        !extensions(s, header_len, ldq_be_p(h + 8), ldl_be_p(h + 16), backing) ||
        !load_table(s, s->l1_offset, s->l1_count, &s->l1) ||
        !load_table(s, s->ref_offset, s->ref_count, &s->refs) ||
        !validate(s, ldl_be_p(h + 60), ldq_be_p(h + 64))) {
        return false;
    }
    b->length = length;
    return true;
}

/* Use the same allocation and COW paths for a disposable in-memory disk.
 * The sparse memfd contains only qcow2 metadata and clusters the guest dirties. */
bool qcow2_overlay(BlockBackend* b, uint64_t length) {
    enum { SHIFT = 16,
           C = 1 << SHIFT };
    uint8_t h[104] = {0};
    uint64_t n = DIV_ROUND_UP(length, (uint64_t)C * (C / 8));
    if (n > MAX_L1_BYTES / 8 || !n) {
        return fail(EINVAL);
    }
    uint64_t total = 3 + DIV_ROUND_UP(n * 8, C);
    stl_be_p(h, QCOW_MAGIC);
    stl_be_p(h + 4, 3);
    stl_be_p(h + 20, SHIFT);
    stq_be_p(h + 24, length);
    stl_be_p(h + 36, n);
    stq_be_p(h + 40, 3 * C);
    stq_be_p(h + 48, C);
    stl_be_p(h + 56, 1);
    stl_be_p(h + 96, 4);
    stl_be_p(h + 100, sizeof(h));
    uint64_t ref = cpu_to_be64(2 * C);
    uint16_t counts[3 + MAX_L1_BYTES / C];
    for (unsigned i = 0; i < total; i++) {
        counts[i] = cpu_to_be16(1);
    }
    b->length = total * C;
    BackingFile backing = {0};
    return ftruncate(b->fd, b->length) == 0 &&
           block_file_io(b->fd, h, 0, sizeof(h), true) &&
           block_file_io(b->fd, &ref, C, sizeof(ref), true) &&
           block_file_io(b->fd, counts, 2 * C, total * 2, true) && qcow2_open(b, &backing);
}

static bool sync_dirty_bit(Qcow2* s, bool dirty) {
    if (!write_entry(s, 72, s->features | (dirty ? DIRTY : 0)) || !block_file_sync(s->fd)) {
        s->failed = true;
        return false;
    }
    s->dirty = dirty;
    return true;
}

/* Set the v3 dirty bit durably before publishing metadata changes. A
 * guest flush commits the data and metadata before clearing the bit. */
static bool begin_change(Qcow2* s) {
    return s->dirty || s->version == 2 || sync_dirty_bit(s, true);
}

static bool flush(BlockBackend* b) {
    Qcow2* s = b->opaque;
    if (s->failed) {
        return fail(EIO);
    }
    if (!block_file_sync(s->fd)) {
        s->failed = true;
        return false;
    }
    if (s->dirty && !sync_dirty_bit(s, false)) {
        /* The clean header may already be visible despite the failed
         * sync. Best-effort restore the marker, and stop further I/O. */
        int error = errno;
        sync_dirty_bit(s, true);
        return fail(error);
    }
    return true;
}

static void close_image(BlockBackend* b) {
    Qcow2* s = b->opaque;
    if (!s) {
        return;
    }
    free(s->l1);
    free(s->refs);
    free(s->l2);
    free(s->ref);
    free(s->scratch);
    free(s->packed);
    free(s);
}

static bool ref_change(Qcow2* s, uint64_t cluster, int delta, uint64_t* count) {
    uint64_t i = cluster / s->refs_per_block;
    unsigned j = cluster % s->refs_per_block;
    if (i >= s->ref_count || !s->refs[i] ||
        !load_cluster(s, s->refs[i], &s->ref_cached, s->ref)) {
        return fail(EINVAL);
    }
    uint64_t old = get_ref(s, j);
    if (!delta) {
        *count = old;
        return true;
    }
    if (delta > 0 ? old != 0 : old == 0) {
        return fail(EINVAL);
    }
    if (delta < 0 && old == 1) {
        s->free_hint = MIN(s->free_hint, cluster);
    }
    set_ref(s, j, old + delta);
    unsigned off = j * s->ref_bits / 8;
    return write_at(s, s->ref_cached + off, s->ref + off, MAX(s->ref_bits / 8, 1u));
}

static bool release_clusters(Qcow2* s, uint64_t offset, size_t bytes) {
    uint64_t end = clusters(s, offset + bytes);
    for (uint64_t i = offset >> s->bits; i < end; i++) {
        if (!ref_change(s, i, -1, NULL)) {
            return false;
        }
    }
    return true;
}

/* Grow the table only when an append crosses its coverage. All new
 * metadata lies beyond the old coverage, so its reference blocks can
 * account for the new table and themselves without recursive allocation. */
static bool grow_refs(Qcow2* s, uint64_t first) {
    unsigned per_cluster = s->cluster / 8;
    unsigned old_n = s->ref_count / per_cluster;
    unsigned n = MIN(old_n * 2, MAX_REF_BYTES / s->cluster);
    if (n == old_n) {
        return fail(EFBIG);
    }
    uint64_t start = first * s->cluster;
    unsigned blocks = DIV_ROUND_UP(n, s->refs_per_block - 1);
    uint64_t end = first + n + blocks;
    if (first != (uint64_t)s->ref_count * s->refs_per_block ||
        end > (uint64_t)n * per_cluster * s->refs_per_block || end * s->cluster > OFFSET) {
        return fail(EFBIG);
    }

    uint64_t* refs = calloc(n, s->cluster);
    if (!refs) {
        return false;
    }
    for (unsigned i = 0; i < s->ref_count; i++) {
        refs[i] = cpu_to_be64(s->refs[i]);
    }
    s->ref_cached = 0;
    for (unsigned i = 0; i < blocks; i++) {
        uint64_t pos = (first + n + i) * s->cluster;
        refs[s->ref_count + i] = cpu_to_be64(pos);
        memset(s->ref, 0, s->cluster);
        uint64_t remaining = end - first - (uint64_t)i * s->refs_per_block;
        for (unsigned j = 0; j < MIN(remaining, s->refs_per_block); j++) {
            set_ref(s, j, 1);
        }
        if (!write_at(s, pos, s->ref, s->cluster)) {
            free(refs);
            return false;
        }
    }
    uint8_t header[12];
    stq_be_p(header, start);
    stl_be_p(header + 8, n);
    if (!write_at(s, start, refs, n * s->cluster) ||
        !write_at(s, 48, header, sizeof(header))) {
        free(refs);
        return false;
    }

    uint64_t old = s->ref_offset;
    free(s->refs);
    s->refs = refs;
    s->ref_offset = start;
    s->ref_count = n * per_cluster;
    for (unsigned i = 0; i < s->ref_count; i++) {
        refs[i] = be64_to_cpu(refs[i]);
    }
    return release_clusters(s, old, old_n * s->cluster);
}

/* The caller fills the complete new cluster before linking it. */
static bool allocate(Qcow2* s, uint64_t* pos) {
    for (;;) {
        uint64_t next = clusters(s, s->bytes);
        while (s->free_hint < next) {
            uint64_t index = s->free_hint++;
            uint64_t table = index / s->refs_per_block;
            if (!s->refs[table]) {
                s->free_hint = (table + 1) * s->refs_per_block;
                continue;
            }
            uint64_t count;
            if (!ref_change(s, index, 0, &count)) {
                return false;
            }
            if (!count) {
                *pos = index * s->cluster;
                return ref_change(s, index, 1, NULL);
            }
        }
        s->free_hint = UINT64_MAX;
        uint64_t i = next / s->refs_per_block;
        if (next > (OFFSET >> s->bits)) {
            return fail(EFBIG);
        }
        if (i >= s->ref_count) {
            if (!grow_refs(s, next)) {
                return false;
            }
            continue;
        }
        *pos = next * s->cluster;
        if (s->refs[i]) {
            return ref_change(s, next, 1, NULL);
        }
        /* Use the first allocation of a new range for its own refcount
         * block. This also covers sparse files ending partway into a range. */
        memset(s->ref, 0, s->cluster);
        set_ref(s, next % s->refs_per_block, 1);
        if (!write_at(s, *pos, s->ref, s->cluster) ||
            !write_entry(s, s->ref_offset + i * 8, *pos)) {
            return false;
        }
        s->ref_cached = s->refs[i] = *pos;
    }
}

static bool private_l2(Qcow2* s, unsigned i) {
    uint64_t old = s->l1[i] & OFFSET;
    if (old && (s->l1[i] & COPIED)) {
        return true;
    }
    uint64_t pos = old, count = 0;
    if (old && !ref_change(s, old >> s->bits, 0, &count)) {
        return false;
    }
    if (count != 1) {
        if (!old) {
            memset(s->l2, 0, s->cluster);
        }
        if (!allocate(s, &pos) || !write_at(s, pos, s->l2, s->cluster)) {
            return false;
        }
        s->l2_cached = pos;
    }
    s->l1[i] = pos | COPIED;
    if (!write_entry(s, s->l1_offset + i * 8, s->l1[i])) {
        return false;
    }
    /* Data references belong to L1 roots. Splitting a shared L2 table
     * leaves the number of roots referencing its data unchanged. */
    return !old || pos == old || release_clusters(s, old, s->cluster);
}

#ifdef HAVE_LIBZSTD
/* A descriptor ends on a sector boundary. Stop at the frame that fills
 * the cluster, since the remaining bytes may belong to another cluster. */
static bool decompress_zstd(Qcow2* s, size_t bytes) {
    ZSTD_DStream* stream = ZSTD_createDStream();
    if (!stream) {
        return fail(ENOMEM);
    }
    ZSTD_inBuffer in = {s->packed, bytes, 0};
    ZSTD_outBuffer out = {s->scratch, s->cluster, 0};
    size_t ret = ZSTD_initDStream(stream);
    while (!ZSTD_isError(ret) && out.pos < out.size) {
        size_t before_in = in.pos, before_out = out.pos;
        ret = ZSTD_decompressStream(stream, &out, &in);
        if (in.pos == before_in && out.pos == before_out) {
            break;
        }
    }
    ZSTD_freeDStream(stream);
    return (ret == 0 && out.pos == out.size) || fail(EIO);
}
#endif

static bool decompress_cluster(Qcow2* s, size_t bytes) {
#ifdef HAVE_LIBZSTD
    if (s->features & COMPRESSION_TYPE) {
        return decompress_zstd(s, bytes);
    }
#endif
    z_stream stream = {
        .next_in = s->packed,
        .avail_in = bytes,
        .next_out = s->scratch,
        .avail_out = s->cluster,
    };
    if (inflateInit2(&stream, -12) != Z_OK) {
        return fail(ENOMEM);
    }
    int ret = inflate(&stream, Z_FINISH);
    inflateEnd(&stream);
    if (stream.avail_out || (ret != Z_STREAM_END && ret != Z_BUF_ERROR)) {
        return fail(EIO);
    }
    return true;
}

static bool unpack(Qcow2* s, uint64_t desc) {
    if (s->compressed_cached == desc) {
        return true;
    }
    uint64_t off;
    size_t bytes = compressed_span(s, desc, &off);
    s->compressed_cached = 0;
    if (!s->packed && !(s->packed = malloc(s->cluster * 2))) {
        return false;
    }
    if (!read_at(s, off, s->packed, bytes)) {
        return false;
    }
    if (!decompress_cluster(s, bytes)) {
        return false;
    }
    s->compressed_cached = desc;
    return true;
}

static bool read_data(BlockBackend* b, Mapping m, uint64_t offset, uint8_t* buf, size_t size) {
    Qcow2* s = b->opaque;
    uint64_t host = m.descriptor & OFFSET;
    unsigned within = offset & (s->cluster - 1);
    if (m.descriptor & COMPRESSED) {
        if (!unpack(s, m.descriptor)) {
            return false;
        }
        if (buf != s->scratch) {
            memcpy(buf, s->scratch + within, size);
        }
        return true;
    }
    /* Ordinary and fully populated extended mappings need a single I/O. */
    unsigned part = s->cluster / 32;
    bool mixed = m.bitmap && m.bitmap != ALL_DATA && m.bitmap != ALL_ZERO;
    while (size) {
        unsigned index = within / part;
        size_t n = mixed ? MIN(size, part - within % part) : size;
        if (m.bitmap & (UINT64_C(1) << index)) {
            if (!read_at(s, host + within, buf, n)) {
                return false;
            }
        } else if (m.bitmap & (UINT64_C(1) << (index + 32))) {
            memset(buf, 0, n);
        } else if (!block_read_backing(b, buf, offset, n)) {
            return false;
        }
        offset += n;
        within += n;
        buf += n;
        size -= n;
    }
    return true;
}

static bool write_data(BlockBackend* b, unsigned i, unsigned j, Mapping m, uint64_t offset,
                       uint8_t* buf, size_t size) {
    Qcow2* s = b->opaque;
    unsigned within = offset & (s->cluster - 1);
    uint64_t desc = m.descriptor;
    uint64_t old = desc & OFFSET;
    size_t old_size = s->cluster;
    bool compressed = desc & COMPRESSED;
    if (compressed) {
        old_size = compressed_span(s, desc, &old);
    }
    /* A complete zero overwrite can drop its physical allocation. When
     * a backing image exists, v3 must also mask the parent's data. */
    bool drop = !buf && size == s->cluster && (!b->backing || s->version == 3);
    if (drop && !old && (!b->backing || m.bitmap == ALL_ZERO)) {
        return true;
    }
    s->compressed_cached = 0;
    if (!drop && (desc & COPIED) && m.bitmap == ALL_DATA) {
        if (!buf) {
            memset(s->scratch, 0, size);
            buf = s->scratch;
        }
        return write_at(s, old + within, buf, size);
    }

    /* Compressed, sparse, partially mapped and shared clusters all take
     * the same read-modify-write path. Preserve untouched backing data. */
    if (!drop && (size != s->cluster || !buf)) {
        if (size != s->cluster && !read_data(b, m, offset - within, s->scratch, s->cluster)) {
            return false;
        }
        s->compressed_cached = 0;
        if (buf) {
            memcpy(s->scratch + within, buf, size);
        } else {
            memset(s->scratch + within, 0, size);
        }
        buf = s->scratch;
    }
    if (!begin_change(s) || !private_l2(s, i)) {
        return false;
    }
    uint64_t pos = 0, bitmap = 0, entry_value = 0;
    if (drop) {
        if (b->backing) {
            bitmap = ALL_ZERO;
            entry_value = s->entry_size == 8 ? ZERO : 0;
        }
    } else {
        uint64_t count = 0;
        if (old && !compressed && !ref_change(s, old >> s->bits, 0, &count)) {
            return false;
        }
        pos = old;
        if (count != 1 && !allocate(s, &pos)) {
            return false;
        }
        if (!write_at(s, pos, buf, s->cluster)) {
            return false;
        }
        entry_value = pos | COPIED;
        bitmap = ALL_DATA;
    }

    uint8_t* entry = s->l2 + s->entry_size * j;
    stq_be_p(entry, entry_value);
    if (s->entry_size == 16) {
        stq_be_p(entry + 8, bitmap);
    }
    if (!write_at(s, s->l2_cached + j * s->entry_size, entry, s->entry_size)) {
        return false;
    }
    return !old || pos == old || release_clusters(s, old, old_size);
}

static bool transfer(BlockBackend* b, uint8_t* buf, uint64_t offset, size_t size, bool write) {
    Qcow2* s = b->opaque;
    if (s->failed) {
        return fail(EIO);
    }
    while (size) {
        uint64_t cluster = offset >> s->bits;
        unsigned i = cluster / s->l2_entries;
        unsigned j = cluster % s->l2_entries;
        uint64_t pos = s->l1[i] & OFFSET;
        size_t n = MIN(size, s->cluster - (offset & (s->cluster - 1)));
        Mapping m = {0};
        if (pos) {
            if (!load_cluster(s, pos, &s->l2_cached, s->l2)) {
                return false;
            }
            m = mapping(s, j);
        }
        if (write) {
            if (!write_data(b, i, j, m, offset, buf, n)) {
                /* A failed allocation or refcount update may have already
                 * published metadata. Never mark that image clean. */
                s->failed = true;
                return false;
            }
        } else if (!read_data(b, m, offset, buf, n)) {
            return false;
        }
        if (buf) {
            buf += n;
        }
        offset += n;
        size -= n;
    }
    return true;
}

const BlockDriver qcow2_driver = {
    .transfer = transfer,
    .flush = flush,
    .close = close_image,
};
