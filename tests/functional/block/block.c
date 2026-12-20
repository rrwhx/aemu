/* Round-trip the same requests through raw, qcow2 and a temporary overlay. */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "block/block.h"
#include "hw/block/virtio-blk.h"
#include <assert.h>
#include <fcntl.h>
#include <linux/virtio_blk.h>
#include <signal.h>
#include <sys/resource.h>

enum { PAGE = 4096,
       CLUSTER = 65536,
       SAMPLE = 3 * CLUSTER + 131 };

static uint8_t data[SAMPLE], result[SAMPLE];
static unsigned sync_count, fail_at;
static bool fail_close;

int __real_close(int fd);

int __wrap_close(int fd) {
    int result = __real_close(fd);
    if (!result && fail_close) {
        fail_close = false;
        errno = EIO;
        return -1;
    }
    return result;
}

int __real_fdatasync(int fd);

int __wrap_fdatasync(int fd) {
    if (++sync_count == fail_at) {
        errno = EIO;
        return -1;
    }
    return __real_fdatasync(fd);
}

/* Split requests inside sectors and across cluster boundaries. */
static void transfer(BlockBackend* disk, uint64_t offset, size_t size, bool write) {
    uint8_t* buf = write ? data : result;
    size_t mid = size / 2;
    assert(size >= 2 && size <= SAMPLE);
    struct iovec io[] = {
        {buf, 1},
        {buf + 1, mid - 1},
        {NULL, 0},
        {buf + mid, size - mid},
    };
    uint32_t read = 1;
    assert(block_transfer(disk, io, ARRAY_SIZE(io), offset, write, &read));
    assert(read == (write ? 1 : 1 + size));
}

static void check(BlockBackend* disk, int fd) {
    for (uint64_t off = 0; off < block_length(disk); off += SAMPLE) {
        size_t n = MIN(SAMPLE, block_length(disk) - off);
        assert(pread(fd, data, n, off) == (ssize_t)n);
        transfer(disk, off, n, false);
        assert(!memcmp(data, result, n));
    }
}

static void exercise(BlockBackend* disk, int fd, bool grow) {
    uint64_t length = block_length(disk);
    assert(length >= 4 * CLUSTER);
    check(disk, fd);
    struct iovec bad[] = {{data, 512}, {data, 514}};
    assert(!block_transfer(disk, bad, 2, length - 1024, true, NULL));
    assert(!block_transfer(disk, bad, 1, UINT64_MAX - 255, false, NULL));
    assert(!block_zero(disk, length - 512, 513));
    check(disk, fd); /* No partial modification for an invalid compound request. */

    if (grow) {
        /* Fill more than 8 MiB with 512-byte clusters and 16-bit reference
         * counts to force a second reference table cluster. */
        memset(data, 0x5a, CLUSTER);
        for (uint64_t off = 0; off < length; off += CLUSTER) {
            transfer(disk, off, CLUSTER, true);
            assert(pwrite(fd, data, CLUSTER, off) == CLUSTER);
        }
    }
    /* An aligned hole and partial zero writes must mask backing data. */
    memset(data, 0, sizeof(data));
    uint64_t start = CLUSTER - 1;
    assert(block_zero(disk, start, SAMPLE));
    assert(pwrite(fd, data, SAMPLE, start) == SAMPLE);
    check(disk, fd);

    for (unsigned i = 0; i < 24; i++) {
        uint64_t off = (i * 470017u) % (length - SAMPLE);
        if (i == 1) {
            off = length - SAMPLE;
        }
        for (unsigned j = 0; j < SAMPLE; j++) {
            data[j] = i * 43 + j * 31 + (j >> 11);
        }
        transfer(disk, off, SAMPLE, true);
        assert(pwrite(fd, data, SAMPLE, off) == SAMPLE);
    }
    assert(block_flush(disk));
    check(disk, fd);
}

static void high_offset(const BlockOptions* opts, BlockBackend* disk) {
    uint64_t off = (UINT64_C(1) << 40) + CLUSTER - 3;
    assert(block_length(disk) == (UINT64_C(2) << 40));
    memset(data, 0x63, SAMPLE);
    transfer(disk, off, SAMPLE, true);
    block_close(disk);
    disk = block_open(opts);
    assert(disk);
    transfer(disk, off, SAMPLE, false);
    assert(!memcmp(data, result, SAMPLE));
    transfer(disk, off & UINT32_MAX, SAMPLE, false);
    memset(data, 0, SAMPLE);
    assert(!memcmp(data, result, SAMPLE));
    block_close(disk);
}

static bool dirty(int fd) {
    uint8_t bits[8];
    assert(pread(fd, bits, sizeof(bits), 72) == sizeof(bits));
    return ldq_be_p(bits) & 1;
}

static void virtio_cache(const BlockOptions* opts, bool writeback) {
    VirtioDevice dev;
    VirtioBlkConfig config = {.disk = *opts};
    assert(virtio_blk_init(&dev, &config));
    int fd = open(opts->file, O_RDONLY);
    assert(fd >= 0 && !dirty(fd));
    for (unsigned i = 0; i < 2; i++) {
        struct virtio_blk_outhdr header = {0};
        stl_le_p(&header.type, i ? VIRTIO_BLK_T_FLUSH : VIRTIO_BLK_T_OUT);
        uint8_t status = 0xff;
        struct iovec out[] = {{&header, sizeof(header)}, {data, 512}};
        struct iovec in = {&status, 1};
        VirtioRequest req = {
            .out = out,
            .out_num = i ? 1 : 2,
            .in = &in,
            .in_num = 1,
            .features = writeback ? UINT64_C(1) << VIRTIO_BLK_F_FLUSH : 0,
        };
        uint32_t used = 0;
        assert(dev.ops->request(dev.opaque, &req, &used) == VIRTIO_COMPLETE);
        assert(used == 1 && status == (i && !writeback ? VIRTIO_BLK_S_UNSUPP : VIRTIO_BLK_S_OK));
        assert(dirty(fd) == (!i && writeback));
    }
    dev.ops->destroy(dev.opaque);
    assert(!close(fd));
}

static void failed_update(const BlockOptions* opts, BlockBackend* disk, unsigned fail_sync) {
    int fd = open(opts->file, O_RDONLY);
    assert(fd >= 0 && !dirty(fd));
    if (fail_sync) {
        fail_at = fail_sync;
    } else {
        /* Permit metadata updates but fail extension of the file. */
        off_t length = lseek(fd, 0, SEEK_END);
        assert(length > 0 && signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
        struct rlimit limit = {length, length};
        assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
    }
    struct iovec io = {data, 512};
    assert(block_transfer(disk, &io, 1, 0, true, NULL) == (fail_sync > 1));
    assert(!block_flush(disk));
    assert(!block_transfer(disk, &io, 1, CLUSTER, true, NULL));
    assert(!block_close(disk) && *opts->write_failed);
    assert(dirty(fd) && !block_open(opts));
    assert(!close(fd));
}

static void reuse(const BlockOptions* opts, BlockBackend* disk) {
    int fd = open(opts->file, O_RDONLY);
    assert(fd >= 0);
    memset(data, 0x87, CLUSTER);
    transfer(disk, 0, CLUSTER, true);
    off_t size = lseek(fd, 0, SEEK_END);
    assert(size > 0);
    for (unsigned i = 0; i < 12; i++) {
        assert(block_zero(disk, 0, CLUSTER));
        transfer(disk, 0, CLUSTER, true);
        assert(size == lseek(fd, 0, SEEK_END));
    }
    assert(!close(fd));
}

int main(int argc, char** argv) {
    assert(argc == 3 || argc == 4);
    const char* test = argv[1];
    bool failed = false;
    BlockOptions opts = {
        .file = argv[2],
        .write_failed = &failed,
        .format = !strcmp(test, "bad-qcow2") ? BLOCK_QCOW2 : BLOCK_AUTO,
        .snapshot = !strcmp(test, "snapshot"),
        .readonly = !strcmp(test, "readonly"),
        .backing = strcmp(test, "no-backing") != 0,
    };
    if (!strcmp(test, "writeback") || !strcmp(test, "writethrough")) {
        virtio_cache(&opts, !strcmp(test, "writeback"));
        return 0;
    }
    BlockBackend* disk = block_open(&opts);
    if (!strcmp(test, "unsupported")) {
        assert(!disk && errno == ENOTSUP);
        return 0;
    }
    if (!strncmp(test, "bad", 3) || !strcmp(test, "no-backing")) {
        assert(!disk);
        return 0;
    }
    assert(disk);
    if (!strcmp(test, "high")) {
        high_offset(&opts, disk);
        return 0;
    }
    if (!strncmp(test, "fail-", 5)) {
        failed_update(&opts, disk, atoi(test + 5));
        return 0;
    }
    if (!strncmp(test, "error-", 6)) {
        transfer(disk, 0, 512, true);
        if (!strcmp(test, "error-close")) {
            fail_close = true;
        } else {
            fail_at = sync_count + 1;
            if (!strcmp(test, "error-retry")) {
                assert(!block_flush(disk) && errno == EIO);
                assert(block_flush(disk));
            }
        }
        assert(!block_close(disk) && errno == EIO && failed);
        return 0;
    }
    if (!strcmp(test, "close-sync")) {
        transfer(disk, 0, 512, true);
        unsigned before = sync_count;
        assert(block_close(disk) && !failed);
        assert(sync_count > before);
        return 0;
    }
    if (!strcmp(test, "reuse")) {
        reuse(&opts, disk);
    } else if (!strcmp(test, "corrupt-stream")) {
        struct iovec io = {data, 512};
        assert(!block_transfer(disk, &io, 1, 0, false, NULL));
    } else if (!strcmp(test, "magic")) {
        memcpy(data, "xFI\xfb", 4);
        transfer(disk, 0, 512, true);
        memcpy(data, "Q123", 4);
        transfer(disk, 0, 512, true);
        assert(block_zero(disk, 0, 512));
        struct iovec split[] = {{(void*)"Q", 1}, {(void*)"FI\xfb", 3}};
        assert(!block_transfer(disk, split, 2, 0, true, NULL));
        assert(!failed);
        transfer(disk, 0, 4, false);
        assert(ldl_be_p(result) == 0);
        struct iovec io = {(uint8_t*)"QFI\xfb", 4};
        assert(!block_transfer(disk, &io, 1, 0, true, NULL));
        io.iov_len = 2;
        assert(block_transfer(disk, &io, 1, 0, true, NULL));
        io.iov_base = (uint8_t*)"I\xfb";
        assert(!block_transfer(disk, &io, 1, 2, true, NULL));
        block_close(disk);
        opts.format = BLOCK_RAW;
        disk = block_open(&opts);
        assert(disk && block_transfer(disk, &io, 1, 2, true, NULL));
    } else {
        assert(argc == 4);
        int fd = open(argv[3], O_RDWR);
        assert(fd >= 0 && lseek(fd, 0, SEEK_END) == (off_t)block_length(disk));
        if (opts.readonly) {
            struct iovec io = {data, 512};
            assert(!block_transfer(disk, &io, 1, 0, true, NULL) && errno == EROFS);
            assert(!block_zero(disk, 0, 512) && errno == EROFS);
            check(disk, fd);
        } else {
            BlockOptions duplicate = opts;
            duplicate.snapshot = false;
            assert(!block_open(&duplicate)); /* reject a second writer */
            exercise(disk, fd, !strcmp(test, "grow"));
        }
        assert(!close(fd));
    }
    block_close(disk);
    return 0;
}
