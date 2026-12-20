/* Run as PID 1 against Linux's NVMe and VirtIO drivers. All writes target
 * disposable fixture images checked by the host side of this test. */
#include <nolibc.h>
#include <linux/fs.h>
#include <linux/nvme_ioctl.h>
#include <linux/reboot.h>

#define CHECK(expr)                                                     \
    do {                                                                \
        if (!(expr)) {                                                  \
            printf("AEMU_NVME_FAILED at %d (%s), errno %d\n", __LINE__, \
                   #expr, errno);                                       \
            return -1;                                                  \
        }                                                               \
    } while (0)

enum { IO_SIZE = 128 * 1024,
       START_LBA = 8 };

static int open_disk(const char* path) {
    /* Namespace discovery runs asynchronously. */
    for (unsigned i = 0; i < 1000; ++i) {
        int fd = open(path, O_RDONLY);
        if (fd >= 0 || errno != ENOENT) {
            return fd;
        }
        const struct timespec delay = {.tv_nsec = 10000000};
        nanosleep(&delay, NULL);
    }
    return -1;
}

static int nvme_io(int fd, unsigned opcode, unsigned lba, unsigned blocks, void* buffer) {
    struct nvme_passthru_cmd io = {
        .opcode = opcode,
        .nsid = 1,
        .addr = (uintptr_t)buffer,
        .data_len = buffer ? blocks * 512 : 0,
        .cdw10 = lba,
        .cdw12 = blocks ? blocks - 1 : 0,
    };
    if (opcode == 1) {
        io.cdw12 |= 1u << 30; /* Force unit access */
    }
    return ioctl(fd, NVME_IOCTL_IO_CMD, &io);
}

static int test_controller(int fd, const char* ctrl) {
    /* The Identify payload crosses a page. I/O passthrough also exercises
     * the driver's SGL path on recent kernels. */
    static _Alignas(4096) unsigned char pages[512 + IO_SIZE];
    unsigned char* data = pages + 512;
    struct nvme_passthru_cmd id = {
        .opcode = 6,
        .addr = (uintptr_t)data,
        .data_len = 4096,
        .cdw10 = 1,
    };
    CHECK(!ioctl(fd, NVME_IOCTL_ADMIN_CMD, &id));
    CHECK(!memcmp(data + 4, "AEMU-test-1234567890", 20));
    CHECK(data[512] == 0x66 && data[513] == 0x44 && data[516] == 1);
    CHECK(ioctl(fd, NVME_IOCTL_ID, NULL) == 1);
    CHECK(!nvme_io(fd, 2, 0, 1, data));
    CHECK(!memcmp(data, "NVMe writable", 13));
    puts("AEMU_NVME_IDENTIFY_OK");

    for (unsigned i = 0; i < IO_SIZE; ++i) {
        data[i] = i * 37 + (i >> 9);
    }
    CHECK(!nvme_io(fd, 1, START_LBA, IO_SIZE / 512, data));
    CHECK(!nvme_io(fd, 0, 0, 0, NULL));
    CHECK(!nvme_io(fd, 5, START_LBA, IO_SIZE / 512, data));
    data[100] ^= 1;
    CHECK((nvme_io(fd, 5, START_LBA, 1, data) & 0x7ff) == 0x285);
    CHECK((nvme_io(fd, 2, 0xffffffff, 1, data) & 0x7ff) == 0x80);
    CHECK(!nvme_io(fd, 8, START_LBA + 3, 1, NULL));
    memset(data, 0, IO_SIZE);
    CHECK(!nvme_io(fd, 2, START_LBA, IO_SIZE / 512, data));
    for (unsigned i = 0; i < IO_SIZE; ++i) {
        unsigned char expected = i >> 9 == 3 ? 0 : i * 37 + (i >> 9);
        CHECK(data[i] == expected);
    }
    puts("AEMU_NVME_IO_OK");

    struct nvme_passthru_cmd smart = {
        .opcode = 2,
        .nsid = 0xffffffff,
        .addr = (uintptr_t)data,
        .data_len = 512,
        .cdw10 = (127 << 16) | 2,
    };
    CHECK(!ioctl(fd, NVME_IOCTL_ADMIN_CMD, &smart));
    CHECK((data[1] || data[2]) && data[64] && data[80]);
    int admin = open(ctrl, O_RDWR);
    CHECK(admin >= 0);
    CHECK(!ioctl(admin, NVME_IOCTL_RESET, NULL));
    CHECK(!close(admin));
    CHECK(!nvme_io(fd, 2, 0, 1, data));
    CHECK(!memcmp(data, "NVMe writable", 13));
    puts("AEMU_NVME_RESET_OK");
    /* Exercise the block layer as well as direct NVMe commands. */
    CHECK(lseek(fd, 1024 * 1024, SEEK_SET) == 1024 * 1024);
    memset(data, 0x5a, IO_SIZE);
    CHECK(write(fd, data, IO_SIZE) == IO_SIZE);
    CHECK(!fsync(fd));
    memset(data, 0, IO_SIZE);
    CHECK(!nvme_io(fd, 2, 2048, IO_SIZE / 512, data));
    for (unsigned i = 0; i < IO_SIZE; i++) {
        CHECK(data[i] == 0x5a);
    }
    return 0;
}

static int test_disks(void) {
    static const char* paths[] = {"/dev/nvme0n1", "/dev/nvme1n1"};
    static const char* controllers[] = {"/dev/nvme0", "/dev/nvme1"};
    int writable = -1;
    for (int i = 0; i < 2; ++i) {
        int fd = open_disk(paths[i]);
        int ro;
        CHECK(fd >= 0);
        CHECK(!ioctl(fd, BLKROGET, &ro));
        if (ro) {
            char data[512];
            CHECK(read(fd, data, sizeof(data)) == sizeof(data));
            CHECK(!memcmp(data, "NVMe readonly", 13));
            puts("AEMU_NVME_READONLY_OK");
        } else {
            CHECK(writable == -1);
            writable = i;
        }
        CHECK(!close(fd));
    }
    CHECK(writable != -1);
    int fd = open(paths[writable], O_RDWR);
    CHECK(fd >= 0);
    CHECK(!test_controller(fd, controllers[writable]));
    CHECK(!close(fd));
    return 0;
}

static int test_virtio(void) {
    static const char* paths[] = {"/dev/vda", "/dev/vdb"};
    unsigned char buffer[512];
    unsigned seen = 0;
    for (unsigned i = 0; i < 2; i++) {
        int fd = open_disk(paths[i]);
        CHECK(fd >= 0);
        CHECK(read(fd, buffer, sizeof(buffer)) == sizeof(buffer));
        if (!memcmp(buffer, "VirtIO PCI disk", 15)) {
            seen |= 1;
        } else if (!memcmp(buffer, "VirtIO MMIO disk", 16)) {
            seen |= 2;
        }
        CHECK(!close(fd));
    }
    CHECK(seen == 3);
    int fd = open_disk("/dev/hwrng");
    CHECK(fd >= 0);
    CHECK(read(fd, buffer, 32) == 32);
    CHECK(!close(fd));
    puts("AEMU_NVME_VIRTIO_OK");
    return 0;
}

static int check_interrupts(void) {
    unsigned mode = 0;
    static const char* config[] = {
        "/sys/bus/pci/devices/0000:00:01.0/config",
        "/sys/bus/pci/devices/0000:00:02.0/config",
    };
    mkdir("/sys", 0755);
    CHECK(!mount("sysfs", "/sys", "sysfs", 0, NULL));
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t data[256];
        int fd = open(config[i], O_RDONLY);
        CHECK(fd >= 0);
        CHECK(read(fd, data, sizeof(data)) == sizeof(data));
        CHECK(!close(fd));
        CHECK(data[9] == 2 && data[10] == 8 && data[11] == 1);
        unsigned enabled = 0;
        for (unsigned cap = data[0x34], n = 0; cap; n++) {
            CHECK(n < 48 && cap >= 0x40 && cap <= 0xfc);
            if (data[cap] == 0x11 && (data[cap + 3] & 0x80)) {
                enabled |= 2;
            }
            if (data[cap] == 5 && (data[cap + 2] & 1)) {
                enabled |= 1;
            }
            cap = data[cap + 1];
        }
        CHECK(enabled != 3 && (!i || mode == enabled));
        mode = enabled;
    }
    puts(mode == 2 ? "AEMU_NVME_MSIX" : mode ? "AEMU_NVME_MSI"
                                             : "AEMU_NVME_INTX");
    return 0;
}

int main(int argc, char** argv) {
    if (!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) && !test_disks() &&
        (argc == 1 || (argc == 2 && !strcmp(argv[1], "aemu-virtio") &&
                       !test_virtio() && !check_interrupts()))) {
        puts("AEMU_INIT_OK");
    }
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    return 1;
}
