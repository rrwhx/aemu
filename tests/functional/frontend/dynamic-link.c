/* Exercise the guest dynamic linker, including data relocations and TLS. */
#ifdef BUILD_DSO
static int value = 40;
int* relocated = &value;
static __thread int tls_value = 1;

__attribute__((constructor)) static void initialize(void) {
    ++value;
}

int next_value(void) {
    return *relocated + tls_value++;
}
#else
#include <dlfcn.h>
#include <elf.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdbool.h>
#include <sys/uio.h>
#include <time.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/stat.h>
#include <unistd.h>

extern int next_value(void);
extern void _start(void);

extern int ppoll(struct pollfd*, nfds_t, const struct timespec*, const void*);
extern int dup3(int, int, int);
extern int pipe2(int*, int);

static int check_iov(int fd) {
    char buf[8] = {0};
    size_t page = getpagesize();
    char* area = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (area == MAP_FAILED || mprotect(area + page, page, PROT_NONE)) {
        return 10;
    }
    char target[8];
    struct stat link;
    if (readlink("/aemu-lib/dangling", target, sizeof(target)) != 6 || memcmp(target, "absent", 6) ||
        fstatat(AT_FDCWD, "/aemu-lib/dangling", &link, AT_SYMLINK_NOFOLLOW) ||
        !S_ISLNK(link.st_mode) || !stat("/aemu-lib/dangling", &link)) {
        return 20;
    }
    /* The file ends before the inaccessible page. Ordinary and positioned
     * transfers must accept the same prefix as vector I/O. */
    char* edge = area + page - 5;
    if (read(fd, edge, 10) != 5 || memcmp(edge, "hello", 5) || read(fd, edge, 10) != 0 ||
        pread(fd, edge, 10, 0) != 5 || pwrite(fd, edge, 10, 0) != 5 ||
        lseek(fd, 0, SEEK_CUR) != 5 || lseek(fd, 0, SEEK_SET) ||
        write(fd, edge, 10) != 5 || lseek(fd, 0, SEEK_SET) ||
        read(fd, area + page, 1) != -1 || write(fd, area + page, 1) != -1 ||
        write(fd, area + page, 0) != 0) {
        return 19;
    }
    struct iovec v[] = {{buf, sizeof(buf)}, {area + page, 1}, {buf, 1}};
    if (readv(fd, v, 3) != 5 || memcmp(buf, "hello", 5) || readv(fd, v, 3) != 0 ||
        preadv(fd, &v[1], 1, 0) != -1) {
        return 11;
    }
    v[0].iov_len = 2;
    if (preadv(fd, v, 3, 0) != 2 || pwritev(fd, v, 3, 0) != 2 ||
        lseek(fd, 0, SEEK_CUR) != 5 || lseek(fd, 0, SEEK_SET) ||
        writev(fd, v, 3) != 2 || lseek(fd, 0, SEEK_CUR) != 2) {
        return 12;
    }
    v[0] = (struct iovec){area + page, 0};
    v[1] = (struct iovec){area + page - 2, 4};
    if (preadv(fd, v, 3, 0) != 2 || memcmp(area + page - 2, "he", 2) ||
        pwritev(fd, v, 3, 0) != 2 || munmap(area, 2 * page) || lseek(fd, 0, SEEK_SET)) {
        return 13;
    }
    return 0;
}

static int check_descriptors(const struct stat* exe) {
    struct stat st;
    char path[4096], target[4096];
    int proc = open("/proc/self", O_RDONLY | O_DIRECTORY);
    int dir = dup(proc);
    struct pollfd unused = {256, POLLIN, 0};
    if (dir < 0 || close(proc) || fcntl(256, F_GETFD) != -1 ||
        poll(&unused, 1, 0) != 1 || unused.revents != POLLNVAL ||
        dup2(-1, 256) != -1 || dup2(dir, 256) != 256 ||
        dup(dir) != proc || close(proc) ||
        dup3(dir, 257, O_CLOEXEC) != 257 || dup3(dir, dir, 0) != -1 ||
        fcntl(dir, F_DUPFD_CLOEXEC, 258) != 258 || fcntl(258, F_GETFD) != FD_CLOEXEC ||
        close(258) || fstatat(dir, "exe", &st, 0) || st.st_ino != exe->st_ino ||
        fstatat(dir, "exe", &st, AT_SYMLINK_NOFOLLOW) || !S_ISLNK(st.st_mode)) {
        return 6;
    }
    int fd = openat(256, "./exe", O_RDONLY);
    ssize_t len = readlinkat(257, "exe", path, sizeof(path));
    if (fd < 0 || fstat(fd, &st) || st.st_dev != exe->st_dev || st.st_ino != exe->st_ino ||
        len <= 0 || readlink("/proc/self/exe", target, sizeof(target)) != len ||
        memcmp(path, target, len) || close(fd) || close(dir) || close(256) || close(257)) {
        return 7;
    }
    dir = open("/aemu-lib", O_RDONLY | O_DIRECTORY);
    fd = openat(dir, "exe", O_RDWR);
    int error = check_iov(fd);
    if (error) {
        return error;
    }
    int copy = dup(fd);
    char buf[6] = {0};
    struct iovec v[] = {{buf, 2}, {buf + 2, 4}};
    if (copy < 0 || close(dir) || readv(fd, NULL, 0) != 0 ||
        readv(fd, v, 2) != 5 || memcmp(buf, "hello", 6) ||
        readv(copy, v, 2) != 0 || pwritev(copy, v, 2, 2) != 6 ||
        lseek(fd, 0, SEEK_CUR) != 5 || close(fd)) {
        return 8;
    }
    memset(buf, 0, sizeof(buf));
    struct pollfd ready[] = {{copy, POLLIN, 0}, {-1, POLLIN, -1}};
    struct timespec zero = {0};
    if (preadv(copy, v, 2, 2) != 6 || memcmp(buf, "hello", 6) ||
        poll(ready, 2, 0) != 1 || ready[0].revents != POLLIN || ready[1].revents ||
        ppoll(ready, 2, &zero, NULL) != 1 || close(copy)) {
        return 9;
    }
    return 0;
}

/* Fill all 64 slots under the test limit. The loader must have closed the
 * main ELF and interpreter before guest descriptor allocation begins. */
static int check_small_fd_limit(void) {
    struct stat before, after;
    int fd = open("/proc/self/exe", O_RDONLY);
    if (fd != 3 || fstat(fd, &before)) {
        return 14;
    }
    for (int n = 4; n < 31; n++) {
        if (dup(fd) != n) {
            return 15;
        }
    }
    int pair[2];
    if (pipe2(pair, O_CLOEXEC) || pair[0] != 31 || pair[1] != 32 ||
        fcntl(pair[0], F_GETFD) != FD_CLOEXEC || fcntl(pair[1], F_GETFD) != FD_CLOEXEC ||
        open("/proc/self/exe", O_RDONLY) != 33 || fcntl(fd, F_DUPFD, 34) != 34 ||
        fcntl(34, F_GETFD) != 0 || fcntl(fd, F_DUPFD_CLOEXEC, 35) != 35 ||
        fcntl(35, F_GETFD) != FD_CLOEXEC) {
        return 16;
    }
    for (int n = 36; n < 63; n++) {
        if (dup(fd) != n) {
            return 17;
        }
    }
    if (fcntl(fd, F_DUPFD_CLOEXEC, 63) != 63 || dup(fd) != -1 || close(5) ||
        open("/proc/self/exe", O_RDONLY) != 5 || fstat(5, &after) ||
        before.st_dev != after.st_dev || before.st_ino != after.st_ino) {
        return 18;
    }
    return 0;
}

static int check_proc(const char* program) {
    int dir = open("/proc/self", O_RDONLY | O_DIRECTORY);
    int fd = openat(dir, "auxv", O_RDONLY | O_CLOEXEC);
    unsigned long aux[128];
    ssize_t bytes = read(fd, aux, sizeof(aux));
    if (bytes <= 0 || bytes % (2 * sizeof(long)) || fcntl(fd, F_GETFD) != FD_CLOEXEC || close(fd)) {
        return 30;
    }
    bool found = false;
    for (size_t i = 0; i + 1 < (size_t)bytes / sizeof(long); i += 2) {
        if (aux[i] == AT_ENTRY) {
            found = aux[i + 1] == getauxval(AT_ENTRY);
        }
    }
    if (!found) {
        return 31;
    }
    char buf[32768];
    fd = openat(dir, "cmdline", O_RDONLY);
    bytes = read(fd, buf, sizeof(buf));
    size_t len = strlen(program) + 1;
    if (bytes != (ssize_t)(len + sizeof("dynamic")) || memcmp(buf, program, len) ||
        memcmp(buf + len, "dynamic", sizeof("dynamic")) || close(fd) || close(dir)) {
        return 32;
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/maps", (long)getpid());
    fd = open(path, O_RDONLY);
    bytes = read(fd, buf, sizeof(buf) - 1);
    if (bytes <= 0 || close(fd)) {
        return 33;
    }
    buf[bytes] = 0;
    if (!strstr(buf, "[stack]") || !strstr(buf, "libaemu-start.so") || strstr(buf, "/aemu-system-")) {
        return 34;
    }
#if defined(__aarch64__) || defined(__riscv) || defined(__loongarch__)
    fd = open("/proc/cpuinfo", O_RDONLY);
    bytes = read(fd, buf, sizeof(buf) - 1);
    if (bytes <= 0 || close(fd)) {
        return 35;
    }
    buf[bytes] = 0;
#if defined(__aarch64__)
    const char* marker = "CPU implementer";
#elif defined(__riscv)
    const char* marker = "rv64i";
#else
    const char* marker = "Loongson-64bit";
#endif
    if (!strstr(buf, marker)) {
        return 36;
    }
#endif
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "small-fd-limit")) {
        return check_small_fd_limit();
    }
    if (argc != 2 || strcmp(argv[1], "dynamic") ||
        strcmp((const char*)getauxval(AT_EXECFN), argv[0]) ||
        getauxval(AT_ENTRY) != (unsigned long)_start ||
        !getauxval(AT_PHDR) || !getauxval(AT_PHNUM) ||
        !getauxval(AT_BASE) || memcmp((void*)getauxval(AT_BASE), ELFMAG, SELFMAG)) {
        return 1;
    }
    struct stat main_file, self;
    int fd = open("/proc/self/exe", O_RDONLY);
    if (fd < 0 || fstat(fd, &self) || stat(argv[0], &main_file) ||
        self.st_dev != main_file.st_dev || self.st_ino != main_file.st_ino || close(fd)) {
        return 4;
    }
    char link[48], prefix[2] = {0, '!'};
    snprintf(link, sizeof(link), "/proc/%ld/exe", (long)getpid());
    if (readlink(link, prefix, 1) != 1 || prefix[0] != '/' || prefix[1] != '!' ||
        stat(link, &self) || self.st_dev != main_file.st_dev || self.st_ino != main_file.st_ino) {
        return 5;
    }
    int error = check_proc(argv[0]);
    if (error) {
        return error;
    }
    error = check_descriptors(&main_file);
    if (error) {
        return error;
    }
    if (next_value() != 42) {
        return 2;
    }
    void* handle = dlopen("libaemu-late.so", RTLD_NOW);
    int (*next)(void) = handle ? dlsym(handle, "next_value") : NULL;
    if (!next || next() != 42 || next() != 43 || dlclose(handle)) {
        return 3;
    }
    return write(1, "dynamic OK\n", 11) != 11;
}
#endif
