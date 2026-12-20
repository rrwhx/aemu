/* Linux exercises the AEMU PCI transport directly through sysfs. */
#include <nolibc.h>
#include <linux/pci_regs.h>
#include <linux/reboot.h>
#include "aemu/b200.h"

#define DEVICE "/sys/bus/pci/devices/0000:00:01.0/"

static void poweroff(void) {
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    exit(1);
}

#define CHECK(expr)                                                       \
    do {                                                                  \
        if (!(expr)) {                                                    \
            printf("B200 test failed at %s:%u (%s) errno=%d\n", __FILE__, \
                   __LINE__, #expr, errno);                               \
            poweroff();                                                   \
        }                                                                 \
    } while (0)

static uint32_t read32(uintptr_t base, unsigned off) {
    return *(volatile uint32_t*)(base + off);
}

static void write32(uintptr_t base, unsigned off, uint32_t value) {
    __sync_synchronize();
    *(volatile uint32_t*)(base + off) = value;
}

static void write64(uintptr_t base, unsigned off, uint64_t value) {
    write32(base, off, value);
    write32(base, off + 4, value >> 32);
}

static unsigned wait_status(uintptr_t base) {
    for (unsigned i = 0; i < 1000000; i++) {
        uint32_t status = read32(base, AEMU_ACCEL_STATUS);
        if (status != AEMU_ACCEL_BUSY) {
            __sync_synchronize();
            return status;
        }
    }
    return AEMU_ACCEL_BUSY;
}

static void print(const char* str) {
    printf("%s", str);
}

#include "commands.h"
#define B200_CUBIN
#include "workload.h"

static void diagnose(void) {
    printf("status=%x error=%x pc=%x:%x detail=%x warp=%u\n",
           read32(control, AEMU_ACCEL_STATUS), read32(control, AEMU_ACCEL_ERROR),
           read32(control, AEMU_B200_PC_HI), read32(control, AEMU_B200_PC_LO),
           read32(control, AEMU_ACCEL_DETAIL), read32(control, AEMU_B200_WARP));
}

static void* map(const char* name, unsigned bytes) {
    int fd = open(name, O_RDWR);
    CHECK(fd >= 0);
    void* ptr = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(ptr != MAP_FAILED && !close(fd));
    return ptr;
}

static unsigned load_image(const char* file) {
    static unsigned char image[sizeof(buf->image)];
    int fd = open(file, O_RDONLY);
    CHECK(fd >= 0);
    long size = lseek(fd, 0, SEEK_END);
    CHECK(size > 0 && size <= (long)sizeof(image) && !lseek(fd, 0, SEEK_SET));
    CHECK(read(fd, image, size) == size && !close(fd));
    for (unsigned i = 0; i < size; i++) {
        buf->image[i] = image[i];
    }
    return size;
}

static void verify_gemm(unsigned rows, unsigned depth) {
    for (unsigned i = 0; i < rows * 16; i++) {
        int sum = 0;
        for (unsigned k = 0; k < depth; k++) {
            sum += left(i / 16, k) * right(k, i % 16);
        }
        CHECK(buf->result[i] == quarters(4 * sum));
    }
    CHECK(buf->result[rows * 16] == 0xdeadbeef);
}

static void test_native(unsigned bytes) {
    configure(8, 128);
    vectors(1003, 2, false);
    set_args(VA(src), VA(other), 1003);
    module_kernel("native", bytes, 28, 8, 128, 0);
    vectors(1003, 2, true);

    /* A[8][8] times B[8][16], one output per thread, four CTAs. */
    for (unsigned i = 0; i < 64; i++) {
        buf->src[i] = quarters(4 * left(i / 8, i % 8));
    }
    for (unsigned i = 0; i < 128; i++) {
        buf->other[i] = quarters(4 * right(i / 16, i % 16));
    }
    configure(2, 8);
    prepare_kernel("gemm", bytes, 24, 2, 8);
    buf->launch.grid[1] = 2;
    buf->launch.block[1] = 4;
    command(VA(launch), AEMU_B200_CUBIN, 1, 0);
    verify_gemm(8, 8);

    /* WMMA takes a row-major A and a column-major B in FP16. */
    for (unsigned i = 0; i < 128; i++) {
        unsigned row = i / 8, k = (i % 8) * 2;
        buf->src[i] = pack(left(row, k), 16, false) |
                      (pack(left(row, k + 1), 16, false) << 16);
        buf->other[i] = pack(right(k, row), 16, false) |
                        (pack(right(k + 1, row), 16, false) << 16);
    }
    configure(1, 32);
    module_kernel("warp_gemm", bytes, 24, 1, 32, 0);
    verify_gemm(16, 16);

    /* The second parameter follows the output pointer. Test the CUDA
     * trap path, then reuse the same entry for an out-of-line call. */
    configure(1, 32);
    buf->cb[226] = 16;
    module_kernel("calls", bytes, 12, 1, 32, AEMU_ACCEL_DEVICE_ERROR);
    CHECK(read32(control, AEMU_ACCEL_DETAIL) == 1);
    buf->cb[226] = 32;
    module_kernel("calls", bytes, 12, 1, 32, 0);
    for (unsigned i = 0; i < 32; i++) {
        CHECK(buf->result[i] == (96 ^ (i + 7)));
    }
    puts("AEMU_B200_NVCC_OK");
}

int main(void) {
    CHECK(!mkdir("/sys", 0755));
    CHECK(!mount("sysfs", "/sys", "sysfs", 0, NULL));
    CHECK(access(DEVICE "driver", F_OK) && errno == ENOENT);
    int fd = open(DEVICE "config", O_RDWR);
    uint32_t id;
    uint16_t cmd;
    CHECK(fd >= 0 && read(fd, &id, 4) == 4 && id == AEMU_B200_ID);
    CHECK(read(fd, &cmd, 2) == 2);
    cmd |= PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
    CHECK(lseek(fd, PCI_COMMAND, SEEK_SET) == PCI_COMMAND);
    CHECK(write(fd, &cmd, 2) == 2 && !close(fd));
    control = (uintptr_t)map(DEVICE "resource0", 4096);
    buf = map(DEVICE "resource2", sizeof(*buf));
    gpu_base = AEMU_B200_VRAM_BASE;
    CHECK(read32(control, AEMU_ACCEL_ID) == AEMU_B200_ID);

    write32(control, AEMU_B200_LIMIT, 42);
    fd = open(DEVICE "reset", O_WRONLY);
    CHECK(fd >= 0 && write(fd, "1", 1) == 1 && !close(fd));
    CHECK(read32(control, AEMU_B200_LIMIT) == AEMU_B200_DEFAULT_LIMIT);
    puts("AEMU_B200_PCI_OK");
    test_module(load_image("/workloads.cubin"));
    if (!access("/native.cubin", F_OK)) {
        test_native(load_image("/native.cubin"));
    }
    puts("AEMU_INIT_OK");
    poweroff();
    return 1;
}
