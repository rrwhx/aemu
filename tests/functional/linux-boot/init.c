#include <nolibc.h>
#include <stdbool.h>
#include <linux/fs.h>
#include <linux/mount.h>

/* nolibc renamed its raw syscall macros. Accept headers from either version. */
#ifdef __nolibc_syscall1
#define smoke_syscall1 __nolibc_syscall1
#define smoke_syscall3 __nolibc_syscall3
#else
#define smoke_syscall1 my_syscall1
#define smoke_syscall3 my_syscall3
#endif

/* MAP_FIXED replaces a warm translation. A child writing after fork must
 * see its private copy; a subsequent read-only mapping must fault on write. */
static int check_mapping(void) {
    unsigned long size = getpagesize();
    volatile int* p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) {
        return 1;
    }
    *p = 17;
    int status;
    pid_t child = fork();
    if (child == 0) {
        *p = 23;
        if (smoke_syscall3(__NR_mprotect, p, size, PROT_READ) || *p != 23) {
            _exit(1);
        }
        *p = 42;
        _exit(2);
    }
    if (child < 0 || waitpid(child, &status, 0) != child ||
        !WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV || *p != 17) {
        return 1;
    }
    if (mmap((void*)p, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED,
             -1, 0) != (void*)p ||
        *p != 0) {
        return 1;
    }
    return munmap((void*)p, size) != 0;
}

static bool disk_is_readonly(const char* device) {
    static const unsigned char attempted_write[512] = {0xa5};
    int fd = open(device, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    int readonly = 0;
    bool readonly_flag = ioctl(fd, BLKROGET, &readonly) == 0 && readonly == 1;
    close(fd);
    if (!readonly_flag) {
        return false;
    }
    fd = open(device, O_WRONLY);
    if (fd < 0) {
        return errno == EACCES || errno == EROFS || errno == EPERM;
    }
    bool rejected = write(fd, attempted_write, sizeof(attempted_write)) == -1 &&
                    (errno == EROFS || errno == EPERM);
    return close(fd) == 0 && rejected;
}

static int check_root_disk(const char* mode, const char* device) {
    static const char path[] = "/aemu-disk-check";
    static const char data[] = "AEMU VirtIO disk persistence\n";
    bool write_test = strcmp(mode, "aemu-disk-write") == 0;
    bool readonly_test = strcmp(mode, "aemu-disk-readonly") == 0;
    if (!write_test && !readonly_test && strcmp(mode, "aemu-disk-read") != 0) {
        return 0;
    }

    int fd = open(path, write_test ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY, 0600);
    if (fd < 0) {
        return 1;
    }
    char saved[sizeof(data)];
    bool ok = write_test
                  ? write(fd, data, sizeof(data)) == sizeof(data) && smoke_syscall1(__NR_fsync, fd) == 0
                  : read(fd, saved, sizeof(saved)) == sizeof(saved) &&
                        memcmp(data, saved, sizeof(data)) == 0;
    if (close(fd) != 0 || !ok) {
        return 1;
    }
    /* PID 1 powers off directly. Let ext2 mark the volume clean after the
     * final write, including in the temporary snapshot. */
    if (write_test && mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL)) {
        return 1;
    }
    if (readonly_test) {
        if (!disk_is_readonly(device)) {
            return 1;
        }
        puts("AEMU_DISK_READONLY_OK");
    } else {
        puts(write_test ? "AEMU_DISK_WRITE_OK" : "AEMU_DISK_PERSISTENCE_OK");
    }
    return 0;
}

static int check_serial(void) {
    char input[193];
    puts("AEMU_SERIAL_READY");
    if (read(0, input, sizeof(input)) != sizeof(input) || input[192] != '\n') {
        return 1;
    }
    for (unsigned i = 0; i < 192; i++) {
        if (input[i] != "0123456789abcdef"[i % 16]) {
            return 1;
        }
    }
    puts("AEMU_SERIAL_OK");
    struct timespec before, after;
    const struct timespec delay = {.tv_nsec = 20000000};
    if (clock_gettime(CLOCK_MONOTONIC, &before) ||
        clock_nanosleep(CLOCK_MONOTONIC, 0, &delay, NULL) ||
        clock_gettime(CLOCK_MONOTONIC, &after)) {
        return 1;
    }
    long long elapsed = (after.tv_sec - before.tv_sec) * 1000000000LL +
                        after.tv_nsec - before.tv_nsec;
    if (elapsed < delay.tv_nsec) {
        return 1;
    }
    puts("AEMU_CLOCK_OK");
    return 0;
}

int main(int argc, char** argv) {
    static const char ready[] = "AEMU_INIT_OK\n";

    if (getpid() != 1 || check_mapping()) {
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "aemu-serial") == 0 && check_serial()) {
            puts("AEMU_SERIAL_CHECK_FAILED");
            reboot(LINUX_REBOOT_CMD_POWER_OFF);
            return 1;
        }
        if (check_root_disk(argv[i], i + 1 < argc ? argv[i + 1] : "/dev/vda")) {
            puts("AEMU_DISK_CHECK_FAILED");
            reboot(LINUX_REBOOT_CMD_POWER_OFF);
            return 1;
        }
    }
    if (write(1, ready, sizeof(ready) - 1) != sizeof(ready) - 1) {
        return 1;
    }

    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    return 1;
}
