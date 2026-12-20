#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "uaccess.h"
#include "mmap.h"
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

bool linux_user_range_access(CPUState* cpu, uint64_t addr, size_t size, unsigned prot) {
    return !size || linux_user_host(cpu, linux_user_untag_address(cpu, addr), size, prot);
}

static bool user_buffer(CPUState* cpu, uint64_t addr, size_t size, bool write, void** host) {
    if (!size) {
        *host = NULL;
        return true;
    }
    if (size > SSIZE_MAX || size - 1 > UINT64_MAX - addr) {
        return false;
    }
    *host = linux_user_host(cpu, addr, size, write ? PROT_WRITE : PROT_READ);
    return *host != NULL;
}

bool linux_user_buffer(CPUState* cpu, uint64_t addr, size_t size, bool write, void** host) {
    return user_buffer(cpu, linux_user_untag_address(cpu, addr), size, write, host);
}

static bool user_copy(CPUState* cpu, uint64_t addr, void* buffer, size_t size, bool write) {
    if (!size) {
        return true;
    }
    void* host;
    if (!user_buffer(cpu, addr, size, write, &host)) {
        return false;
    }
    struct iovec local = {.iov_base = buffer, .iov_len = size};
    struct iovec remote = {.iov_base = host, .iov_len = size};
    ssize_t n = write ? process_vm_writev(getpid(), &local, 1, &remote, 1, 0)
                      : process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    return n == (ssize_t)size;
}

bool copy_from_user(CPUState* cpu, void* dest, uint64_t addr, size_t size) {
    return user_copy(cpu, linux_user_untag_address(cpu, addr), dest, size, false);
}

bool copy_to_user(CPUState* cpu, uint64_t addr, const void* src, size_t size) {
    return user_copy(cpu, linux_user_untag_address(cpu, addr), (void*)src, size, true);
}

/* Some i386 calls pass their argument registers in a word array. */
int linux_user_args32(CPUState* cpu, uint64_t addr, uint64_t args[6], unsigned count) {
    uint32_t words[6];
    assert(count <= ARRAY_SIZE(words));
    if (!copy_from_user(cpu, words, addr, count * sizeof(*words))) {
        return -EFAULT;
    }
    for (unsigned i = 0; i < count; i++) {
        args[i] = le32toh(words[i]);
    }
    return 0;
}

int copy_user_string(CPUState* cpu, uint64_t addr, char* dest, size_t size) {
    const size_t page_size = linux_user_page_size(cpu);
    addr = linux_user_untag_address(cpu, addr);
    while (size) {
        size_t chunk = page_size - (addr & (page_size - 1));
        if (chunk > size) {
            chunk = size;
        }
        if (!user_copy(cpu, addr, dest, chunk, false)) {
            return -EFAULT;
        }
        if (memchr(dest, 0, chunk)) {
            return 0;
        }
        if (UINT64_MAX - addr < chunk) {
            return -EFAULT;
        }
        addr += chunk;
        dest += chunk;
        size -= chunk;
    }
    return -ENAMETOOLONG;
}

void linux_user_resolve_path(CPUState* cpu, char path[PATH_MAX], LinuxPathOperation op) {
    const char* prefix = cpu->runtime.user.interp_prefix;
    if (!prefix || path[0] != '/') {
        return;
    }
    char candidate[PATH_MAX];
    int n = snprintf(candidate, sizeof(candidate), "%s%s", prefix, path);
    struct stat st;
    int flags = op == LINUX_PATH_ENTRY ? AT_SYMLINK_NOFOLLOW : 0;
    if (n >= 0 && (size_t)n < sizeof(candidate) && !fstatat(AT_FDCWD, candidate, &st, flags)) {
        memcpy(path, candidate, n + 1);
    }
}

/* Identify procfs by its directory object. This also works after dup() or
 * chdir(), without interpreting an ordinary file named "exe" specially. */
bool linux_user_in_directory(int dirfd, char* path, const char* directory) {
    char* slash = strrchr(path, '/');
    if (slash == path) {
        return false;
    }
    struct stat dir, self;
    if (slash) {
        *slash = 0;
    }
    int status = fstatat(dirfd, slash ? path : ".", &dir, 0);
    if (slash) {
        *slash = '/';
    }
    return !status && !stat(directory, &self) &&
           dir.st_dev == self.st_dev && dir.st_ino == self.st_ino;
}

static int user_path(CPUState* cpu, int dirfd, uint64_t addr, char path[PATH_MAX],
                     LinuxPathOperation op, const char** link) {
    int status = copy_user_string(cpu, addr, path, PATH_MAX);
    if (status) {
        return status;
    }
    const char* slash = strrchr(path, '/');
    if ((op == LINUX_PATH_LOOKUP || link) && !strcmp(slash ? slash + 1 : path, "exe") &&
        linux_user_in_directory(dirfd, path, "/proc/self")) {
        const char* exe = cpu->runtime.user.exec_path;
        if (link) {
            *link = exe;
            return 0;
        }
        size_t len = strlen(exe);
        if (len >= PATH_MAX) {
            return -ENAMETOOLONG;
        }
        memcpy(path, exe, len + 1);
    } else {
        linux_user_resolve_path(cpu, path, op);
    }
    return 0;
}

int copy_user_path(CPUState* cpu, int dirfd, uint64_t addr, char path[PATH_MAX],
                   LinuxPathOperation op) {
    return user_path(cpu, dirfd, addr, path, op, NULL);
}

int copy_user_link(CPUState* cpu, int dirfd, uint64_t addr, char path[PATH_MAX],
                   const char** exe) {
    *exe = NULL;
    return user_path(cpu, dirfd, addr, path, LINUX_PATH_ENTRY, exe);
}
