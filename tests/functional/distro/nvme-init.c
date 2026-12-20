/* Ubuntu Minimal ships NVMe as modules without an initrd. Hand off PID 1
 * to the distribution's systemd as soon as its root partition is visible. */
#include <nolibc.h>
#include <linux/mount.h>
#include <linux/reboot.h>

static int checked(int result, const char* operation) {
    if (result < 0) {
        printf("AEMU_EARLY_ERROR %s errno=%d\n", operation, errno);
        reboot(LINUX_REBOOT_CMD_POWER_OFF);
        exit(1);
    }
    return result;
}

#define CHECK(expr) checked((expr), #expr)

int main(void) {
    static const char* const modules[] = {MODULES, NULL};
    const char* root = "/dev/nvme0n1p1";
    char* args[] = {"/sbin/init", NULL};
    char* env[] = {"HOME=/", "TERM=linux", "PATH=/sbin:/usr/sbin:/bin:/usr/bin", NULL};

    for (int i = 0; modules[i]; i++) {
        int fd = checked(open(modules[i], O_RDONLY), modules[i]);
        checked(syscall(__NR_finit_module, fd, "", 0), modules[i]);
        CHECK(close(fd));
        printf("AEMU_UBUNTU_MODULE %s\n", modules[i]);
    }
    CHECK(mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
    /* NVMe namespace discovery runs asynchronously. */
    for (int i = 0; i < 1000 && access(root, F_OK); i++) {
        usleep(10000);
    }
    CHECK(mount(root, "/new", "ext4", 0, NULL));
    CHECK(chdir("/new"));
    CHECK(mount("/dev", "dev", NULL, MS_MOVE, NULL));
    CHECK(mount(".", "/", NULL, MS_MOVE, NULL));
    CHECK(chroot("."));
    CHECK(chdir("/"));
    puts("AEMU_UBUNTU_SWITCH_ROOT");
    return CHECK(execve(args[0], args, env));
}
