#define _FILE_OFFSET_BITS 64
#include "qemu/osdep.h"
#include "driver.h"

bool block_file_sync(int fd) {
    int result;
    do {
        result = fdatasync(fd);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

bool block_file_io(int fd, void* data, uint64_t offset, size_t length, bool write) {
    uint8_t* buf = data;
    while (length) {
        size_t chunk = MIN(length, (size_t)SSIZE_MAX);
        ssize_t done = write ? pwrite(fd, buf, chunk, offset) : pread(fd, buf, chunk, offset);
        if (done < 0 && errno == EINTR) {
            continue;
        }
        if (done <= 0) {
            if (!done) {
                errno = EIO;
            }
            return false;
        }
        buf += done;
        length -= done;
        offset += done;
    }
    return true;
}

static bool raw_transfer(BlockBackend* b, uint8_t* buf, uint64_t offset, size_t length,
                         bool write) {
    if (write && !buf) {
        static uint8_t zeros[65536];
        while (length) {
            size_t n = MIN(length, sizeof(zeros));
            if (!block_file_io(b->fd, zeros, offset, n, true)) {
                return false;
            }
            offset += n;
            length -= n;
        }
        return true;
    }
    return block_file_io(b->fd, buf, offset, length, write);
}

const BlockDriver raw_driver = {
    .transfer = raw_transfer,
};
