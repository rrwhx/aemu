/* Synchronous block graph shared by VirtIO transports and NVMe. */
#define _GNU_SOURCE
#define _FILE_OFFSET_BITS 64
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "driver.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>

uint64_t block_length(const BlockBackend* block) {
    return block->length;
}

/* A later successful sync cannot recover bytes lost on an earlier write. */
static void record_write_error(BlockBackend* b) {
    if (!b->write_error) {
        b->write_error = errno ? errno : EIO;
        if (b->write_failed) {
            *b->write_failed = true;
        }
    }
}

bool block_flush(BlockBackend* b) {
    if (b->readonly) {
        return true;
    }
    bool ok = b->driver->flush ? b->driver->flush(b) : block_file_sync(b->fd);
    if (!ok) {
        record_write_error(b);
        return false;
    }
    b->pending = false;
    return true;
}

bool block_close(BlockBackend* b) {
    int saved = errno, error = 0;
    while (b) {
        BlockBackend* next = b->backing;
        if (b->pending) {
            block_flush(b);
        }
        if (b->driver && b->driver->close) {
            b->driver->close(b);
        }
        if (b->fd >= 0 && close(b->fd) < 0 && !b->readonly) {
            record_write_error(b);
        }
        if (b->write_error && !error) {
            error = b->write_error;
            fprintf(stderr, "block image %s: writeback failed: %s\n",
                    b->filename ? b->filename : "(unnamed)", strerror(error));
        }
        free(b->filename);
        free(b);
        b = next;
    }
    errno = error ? error : saved;
    return !error;
}

static bool open_image(BlockBackend* b, BlockFormat format, BackingFile* backing) {
    off_t length = lseek(b->fd, 0, SEEK_END);
    if (length < 0) {
        return false;
    }
    b->length = length;
    if (format == BLOCK_AUTO) {
        uint8_t magic[4] = {0};
        if (length >= 4 && !block_file_io(b->fd, magic, 0, sizeof(magic), false)) {
            return false;
        }
        format = ldl_be_p(magic) == QCOW_MAGIC ? BLOCK_QCOW2 : BLOCK_RAW;
        b->probed = format == BLOCK_RAW;
    }
    if (format == BLOCK_RAW) {
        b->driver = &raw_driver;
        return true;
    }
    if (format == BLOCK_QCOW2) {
        b->driver = &qcow2_driver;
        return qcow2_open(b, backing);
    }
    errno = EINVAL;
    return false;
}

static int image_directory(const char* filename) {
    const char* slash = strrchr(filename, '/');
    char* dir = slash ? strndup(filename, slash == filename ? 1 : slash - filename) : strdup(".");
    if (!dir) {
        return -1;
    }
    int fd = open(dir, O_DIRECTORY | O_CLOEXEC | O_RDONLY);
    free(dir);
    return fd;
}

static BlockBackend* open_chain(const BlockOptions* opts) {
    BlockBackend* top = NULL;
    BlockBackend** link = &top;
    struct stat seen[32];
    int dir = AT_FDCWD;
    BackingFile source = {.format = opts->format};
    const char* name = opts->file;

    for (unsigned depth = 0;; depth++) {
        if (depth == ARRAY_SIZE(seen)) {
            errno = ELOOP;
            goto fail;
        }
        BlockBackend* b = calloc(1, sizeof(*b));
        if (!b) {
            goto fail;
        }
        *link = b;
        b->readonly = depth || opts->readonly || opts->snapshot;
        int flags = (b->readonly ? O_RDONLY : O_RDWR) | O_CLOEXEC;
        b->fd = openat(dir, name, flags | (depth ? O_NOFOLLOW | O_NONBLOCK : 0));
        if (b->fd < 0 || fstat(b->fd, &seen[depth]) < 0) {
            goto fail;
        }
        if (depth && !S_ISREG(seen[depth].st_mode)) {
            errno = EINVAL;
            goto fail;
        }
        for (unsigned i = 0; i < depth; i++) {
            if (seen[i].st_dev == seen[depth].st_dev && seen[i].st_ino == seen[depth].st_ino) {
                errno = ELOOP;
                goto fail;
            }
        }
        if (S_ISREG(seen[depth].st_mode) &&
            flock(b->fd, (b->readonly ? LOCK_SH : LOCK_EX) | LOCK_NB) < 0) {
            goto fail;
        }
        BlockFormat format = source.format;
        source = (BackingFile){0};
        if (!open_image(b, format, &source)) {
            goto fail;
        }
        if (!source.name[0]) {
            break;
        }
        /* Never follow an image-supplied path implicitly. A trusted chain
         * consists of ordinary files adjacent to its top-level image. */
        name = source.name;
        if (!opts->backing || strchr(name, '/') || strchr(name, ':') ||
            !strcmp(name, ".") || !strcmp(name, "..")) {
            errno = EPERM;
            goto fail;
        }
        if (dir == AT_FDCWD && (dir = image_directory(opts->file)) < 0) {
            goto fail;
        }
        /* Reject special files before opening them. The descriptor is
         * checked again after openat in case the directory changed. */
        struct stat st;
        if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            goto fail;
        }
        if (!S_ISREG(st.st_mode)) {
            errno = EPERM;
            goto fail;
        }
        link = &b->backing;
    }
    if (dir >= 0) {
        close(dir);
    }
    return top;

fail:
    if (dir >= 0) {
        close(dir);
    }
    block_close(top);
    return NULL;
}

BlockBackend* block_open(const BlockOptions* opts) {
    if (!opts || !opts->file || (opts->readonly && opts->snapshot)) {
        errno = EINVAL;
        return NULL;
    }
    BlockBackend* top = open_chain(opts);
    if (!top) {
        return NULL;
    }
    if (opts->snapshot) {
        BlockBackend* overlay = calloc(1, sizeof(*overlay));
        if (!overlay) {
            block_close(top);
            return NULL;
        }
        overlay->backing = top;
        overlay->driver = &qcow2_driver;
        overlay->fd = memfd_create("aemu-snapshot", MFD_CLOEXEC);
        if (overlay->fd < 0 || !qcow2_overlay(overlay, top->length)) {
            block_close(overlay);
            return NULL;
        }
        top = overlay;
    }
    top->filename = strdup(opts->file);
    if (!top->filename) {
        block_close(top);
        return NULL;
    }
    top->write_failed = opts->write_failed;
    return top;
}

bool block_read_backing(BlockBackend* b, uint8_t* buf, uint64_t offset, size_t length) {
    BlockBackend* base = b->backing;
    if (base && offset < base->length) {
        size_t part = MIN(length, base->length - offset);
        if (!base->driver->transfer(base, buf, offset, part, false)) {
            return false;
        }
        buf += part;
        length -= part;
    }
    memset(buf, 0, length);
    return true;
}

/* Check one complete guest request before writing any fragment. A raw
 * image selected by probing must remain raw the next time it is opened. */
static bool check_raw_prefix(BlockBackend* b, const struct iovec* iov, unsigned count,
                             uint64_t offset) {
    uint8_t magic[4];
    if (!block_file_io(b->fd, magic, 0, sizeof(magic), false)) {
        record_write_error(b);
        return false;
    }
    for (unsigned i = 0; i < count && offset < sizeof(magic); i++) {
        size_t n = MIN(iov[i].iov_len, sizeof(magic) - offset);
        if (n) {
            memcpy(magic + offset, iov[i].iov_base, n);
            offset += n;
        }
    }
    if (ldl_be_p(magic) == QCOW_MAGIC) {
        errno = EPERM;
        return false;
    }
    return true;
}

bool block_transfer(BlockBackend* b, const struct iovec* iov, unsigned count,
                    uint64_t offset, bool write, uint32_t* read_len) {
    if (write && b->readonly) {
        errno = EROFS;
        return false;
    }
    if (offset > b->length) {
        errno = EINVAL;
        return false;
    }
    uint64_t end = offset;
    for (unsigned i = 0; i < count; i++) {
        if ((!iov[i].iov_base && iov[i].iov_len) || iov[i].iov_len > b->length - end) {
            errno = EINVAL;
            return false;
        }
        end += iov[i].iov_len;
    }
    if (!write && read_len && end - offset > UINT32_MAX - *read_len) {
        errno = EOVERFLOW;
        return false;
    }
    if (write && end != offset) {
        if (b->probed && offset < 4 && b->length >= 4 &&
            !check_raw_prefix(b, iov, count, offset)) {
            return false;
        }
        b->pending = true;
    }
    for (unsigned i = 0; i < count; i++) {
        size_t size = iov[i].iov_len;
        if (size && !b->driver->transfer(b, iov[i].iov_base, offset, size, write)) {
            if (write) {
                record_write_error(b);
            }
            return false;
        }
        offset += size;
        if (!write && read_len) {
            *read_len += size;
        }
    }
    return true;
}

bool block_zero(BlockBackend* b, uint64_t offset, uint64_t length) {
    if (b->readonly) {
        errno = EROFS;
        return false;
    }
    if (offset > b->length || length > b->length - offset) {
        errno = EINVAL;
        return false;
    }
    if (length) {
        b->pending = true;
    }
    while (length) {
        size_t chunk = MIN(length, (uint64_t)SIZE_MAX);
        if (!b->driver->transfer(b, NULL, offset, chunk, true)) {
            record_write_error(b);
            return false;
        }
        offset += chunk;
        length -= chunk;
    }
    return true;
}
