/* Linux PID 1 for the native NVIDIA PCI driver experiment. The sample
 * runs as a separate process against the supplied NVIDIA libraries. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static int load_module(const char* path, const char* params) {
    int fd = open(path, O_RDONLY);
    if (fd < 0 || syscall(SYS_finit_module, fd, params, 0)) {
        perror(path);
        if (fd >= 0) {
            close(fd);
        }
        return -1;
    }
    printf("Loaded %s\n", path);
    close(fd);
    return 0;
}

static void show(const char* path) {
    FILE* f = fopen(path, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            fputs(line, stdout);
        }
        fclose(f);
    }
}

/* No udev in the test initrd. UVM's major number is assigned at load time. */
static int node(const char* name, const char* path, unsigned minor) {
    FILE* f = fopen("/proc/devices", "r");
    if (!f) {
        return -1;
    }
    char line[128], device[80];
    unsigned major;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%u %79s", &major, device) == 2 && !strcmp(device, name)) {
            fclose(f);
            if (mknod(path, S_IFCHR | 0660, makedev(major, minor)) && errno != EEXIST) {
                perror(path);
                return -1;
            }
            printf("Registered %s %u:%u\n", path, major, minor);
            return 0;
        }
    }
    fclose(f);
    printf("No major for %s\n", name);
    return -1;
}

/* Exercise Linux resource assignment before the driver owns BAR1. */
static int resize_bar1(void) {
    static const char resize[] = "/sys/bus/pci/devices/0000:00:01.0/resource1_resize";
    unsigned long long sizes = 0;
    FILE* f = fopen(resize, "r");
    if (!f) {
        perror(resize);
        return -1;
    }
    int valid = fscanf(f, "%llx", &sizes);
    fclose(f);
    if (valid != 1 || sizes <= (1u << 8)) {
        fputs("No larger BAR1 size available\n", stderr);
        return -1;
    }
    unsigned code = 63 - __builtin_clzll(sizes);
    f = fopen(resize, "w");
    if (!f) {
        perror(resize);
        return -1;
    }
    int written = fprintf(f, "%u\n", code);
    if (fclose(f) || written < 0) {
        perror("resize BAR1");
        return -1;
    }
    f = fopen("/sys/bus/pci/devices/0000:00:01.0/resource", "r");
    if (!f) {
        perror("read BAR1");
        return -1;
    }
    unsigned long long base, end, flags;
    for (unsigned i = 0; i < 2; i++) {
        if (fscanf(f, "%llx %llx %llx", &base, &end, &flags) != 3) {
            fclose(f);
            return -1;
        }
    }
    fclose(f);
    if (code > 43 || !base || end < base || end - base + 1 != (1ULL << (20 + code)) ||
        (base & (end - base))) {
        fputs("BAR1 assignment failed\n", stderr);
        return -1;
    }
    printf("AEMU_REBAR_OK base=%#llx size=%llu MiB\n", base, (end - base + 1) >> 20);
    return 0;
}

static int run(char** args) {
    pid_t pid = fork();
    if (pid == 0) {
        execv(args[0], args);
        perror(args[0]);
        _exit(127);
    }
    int status;
    if (pid < 0 || waitpid(pid, &status, 0) != pid) {
        perror("launch");
        return 1;
    }
    int result = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    printf("/%s exit=%d\n", args[0], result);
    return result;
}

int main(int argc, char** argv) {
    if (getpid() != 1) {
        return 2;
    }
    setbuf(stdout, NULL);
    if (mount("sysfs", "/sys", "sysfs", 0, NULL) ||
        mount("proc", "/proc", "proc", 0, NULL) ||
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL)) {
        perror("mount");
        goto out;
    }
    show("/sys/bus/pci/devices/0000:00:01.0/uevent");
    if (argc > 1 && !strcmp(argv[1], "--resize-bar1")) {
        if (resize_bar1()) {
            goto out;
        }
        ++argv;
        --argc;
    }
    if (load_module("/nvidia.ko", "") || node("nvidia", "/dev/nvidiactl", 255) ||
        node("nvidia", "/dev/nvidia0", 0)) {
        goto out;
    }
    /* The optional dual-GPU test puts the second endpoint in slot 2. */
    if (access("/proc/driver/nvidia/gpus/0000:00:02.0/information", F_OK) == 0 &&
        node("nvidia", "/dev/nvidia1", 1)) {
        goto out;
    }
    show("/proc/driver/nvidia/version");
    const char* options = "";
    if (argc >= 3 && !strcmp(argv[1], "managed") && !strcmp(argv[2], "counters")) {
        options = "uvm_perf_access_counter_migration_enable=1 uvm_perf_access_counter_threshold=2";
    }
    if (load_module("/nvidia-uvm.ko", options) || node("nvidia-uvm", "/dev/nvidia-uvm", 0)) {
        goto out;
    }
    puts("AEMU_NVIDIA_MODULES_OK");
    /* PID 1 runs at the root of the test initrd. Pass the arguments after
     * the kernel's -- directly to the sample, including its size options. */
    if (argc < 2) {
        puts("No sample specified");
        goto out;
    }
    for (int i = 1; i < argc;) {
        int next = i + 1;
        while (next < argc && strcmp(argv[next], "--then")) {
            next++;
        }
        argv[next] = NULL;
        if (run(argv + i)) {
            run((char*[]){"driver", NULL});
            break;
        }
        /* R580/R595 populate their UUID cache on the first device open. */
        if (i == 1) {
            show("/proc/driver/nvidia/gpus/0000:00:01.0/information");
        }
        i = next + 1;
    }
out:
    puts("AEMU_NVIDIA_TEST_DONE");
    reboot(RB_POWER_OFF);
    return 1;
}
