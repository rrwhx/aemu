/* Guest PID 1. Query Linux KFD through the distribution's libhsakmt. */
#include <glob.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#include "aemu/accelerator.h"

/* Some libhsakmt headers reference this type before declaring it. */
struct kfd_ioctl_dbg_trap_args;
#include <hsakmt/hsakmt.h>

#ifdef WITH_LIBDRM
extern bool probe_drm(void);
#endif
#ifdef WITH_QUEUE
extern bool probe_queue(void);
#endif

static void show_devices(const char* pattern) {
    glob_t paths = {0};

    if (glob(pattern, 0, NULL, &paths) == GLOB_NOMATCH) {
        printf("%s absent\n", pattern);
    }
    for (size_t i = 0; i < paths.gl_pathc; i++) {
        const char* path = paths.gl_pathv[i];
        struct stat st;

        if (stat(path, &st)) {
            perror(path);
        } else if (S_ISCHR(st.st_mode)) {
            printf("%s char %u:%u\n", path, major(st.st_rdev), minor(st.st_rdev));
        }
    }
    globfree(&paths);
}

/* KFD can register its character device and a CPU node before a GPU
 * finishes probing. This snapshot remains useful if opening KFD fails. */
static void show_topology(void) {
    glob_t paths = {0};
    unsigned gpus = 0;
    int rc = glob("/sys/class/kfd/kfd/topology/nodes/*/gpu_id", 0, NULL, &paths);

    if (rc) {
        printf("KFD sysfs topology unavailable (glob=%d)\n", rc);
    } else {
        for (size_t i = 0; i < paths.gl_pathc; i++) {
            const char* path = paths.gl_pathv[i];
            FILE* f = fopen(path, "r");
            unsigned id;

            if (!f || fscanf(f, "%u", &id) != 1) {
                printf("Cannot read %s\n", path);
                rc = -1;
            } else {
                printf("%s %u\n", path, id);
                gpus += id != 0;
            }
            if (f) {
                fclose(f);
            }
        }
        if (!rc) {
            printf("KFD sysfs nodes=%zu gpu_nodes=%u\n", paths.gl_pathc, gpus);
        }
    }
    globfree(&paths);
}

static bool ok(const char* name, HSAKMT_STATUS status) {
    printf("%s rc=%u\n", name, (unsigned)status);
    return status == HSAKMT_STATUS_SUCCESS;
}

static bool query_nodes(void) {
    HsaSystemProperties system;
    unsigned gpus = 0, mi300x = 0;
    bool valid = true;

    if (!ok("hsaKmtAcquireSystemProperties", hsaKmtAcquireSystemProperties(&system))) {
        return false;
    }
    for (unsigned i = 0; i < system.NumNodes; i++) {
        HsaNodeProperties n;

        if (!ok("hsaKmtGetNodeProperties", hsaKmtGetNodeProperties(i, &n))) {
            valid = false;
            continue;
        }
        printf("node=%u cpus=%u simd=%u device=%04x:%04x drm_minor=%d\n",
               i, n.NumCPUCores, n.NumFComputeCores, n.VendorId, n.DeviceId,
               n.DrmRenderMinor);
        if (n.NumFComputeCores) {
            gpus++;
            mi300x += ((uint32_t)n.DeviceId << 16 | n.VendorId) == AEMU_MI300X_ID;
        }
    }
    printf("libhsakmt nodes=%u gpu_nodes=%u mi300x=%u\n", system.NumNodes,
           gpus, mi300x);
    return ok("hsaKmtReleaseSystemProperties", hsaKmtReleaseSystemProperties()) &&
           valid && mi300x;
}

static bool probe_kfd(void) {
    HsaVersionInfo version;

    if (!ok("hsaKmtOpenKFD", hsaKmtOpenKFD())) {
        return false;
    }
    bool version_ok = ok("hsaKmtGetVersion", hsaKmtGetVersion(&version));
    if (version_ok) {
        printf("KFD ABI %u.%u\n", version.KernelInterfaceMajorVersion,
               version.KernelInterfaceMinorVersion);
    }
    bool nodes_ok = query_nodes();
    return ok("hsaKmtCloseKFD", hsaKmtCloseKFD()) && version_ok && nodes_ok;
}

static const struct Probe {
    const char* name;
    const char* marker;
    bool (*run)(void);
} probes[] = {
    {"kfd", "AEMU_MI_KFD_GPU_OK", probe_kfd},
#ifdef WITH_LIBDRM
    {"drm", "AEMU_MI_DRM_VRAM_OK", probe_drm},
#endif
#ifdef WITH_QUEUE
    {"queue", "AEMU_MI_KFD_GEMM_OK", probe_queue},
#endif
#ifdef WITH_ROCR
    {"rocminfo", "AEMU_MI_ROCMINFO_OK", NULL},
#ifdef WITH_QUEUE
    {"rocr", "AEMU_MI_ROCR_GEMM_OK", NULL},
#ifdef WITH_HIP
    {"hip", "AEMU_MI_HIP_GEMM_OK", NULL},
#endif
#endif
#endif
    {NULL, NULL, NULL}};

int main(int argc, char** argv) {
    const char* name = argc > 1 ? argv[1] : "kfd";
    const struct Probe* probe = probes;
    int status = -1;

    while (probe->name && strcmp(probe->name, name)) {
        probe++;
    }
    if (getpid() != 1) {
        fputs("Run as PID 1 in the guest initramfs\n", stderr);
        return 1;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!probe->name || argc > 2) {
        printf("Unknown or unavailable probe %s\n", name);
    } else if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) ||
               mount("proc", "/proc", "proc", 0, NULL) ||
               mount("sysfs", "/sys", "sysfs", 0, NULL)) {
        perror("mount");
    } else {
        mkdir("/dev/shm", 01777);
        if (mount("tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777")) {
            perror("/dev/shm");
        }
        show_devices("/dev/kfd");
        show_devices("/dev/dri/card*");
        show_devices("/dev/dri/renderD*");
        show_topology();
        /* Keep PID 1 alive to report a fault in a mapped BO. */
        pid_t child = fork();
        if (child == 0) {
            if (probe->run) {
                _exit(probe->run() ? 0 : 1);
            }
            char path[64];
            snprintf(path, sizeof(path), "/%s", name);
            execl(path, path, NULL);
            perror(path);
            _exit(127);
        }
        if (child < 0 || waitpid(child, &status, 0) < 0) {
            perror("probe");
        }
    }
    if (!status) {
        puts(probe->marker);
        puts("AEMU_INIT_OK");
    } else {
        printf("AEMU_MI_FAILED probe=%s status=%d\n", name, status);
    }
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
