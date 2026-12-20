#include "qemu/pread.h"

#include <errno.h>
#include <unistd.h>

bool pread_full(int fd, void* buffer, size_t size, off_t offset) {
    char* p = buffer;
    while (size) {
        ssize_t n = pread(fd, p, size, offset);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        size -= n;
        offset += n;
    }
    return true;
}
