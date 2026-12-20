/* Exercise the mainline Ethos-U DRM accelerator UAPI, including the job
 * scheduler, DMA mappings, interrupt handler and completion fence. */
#include <nolibc.h>
#include <drm/ethosu_accel.h>
#include <linux/reboot.h>

static const uint32_t copy[] = {
    0x123,
    0x130,
    0x4030,
    0,
    0x10131,
    0x4031,
    0,
    0x4032,
    16,
    0x10,
    0xffff0000,
};

/* Vela 5.3.0, Ethos_U65_256. NHWC uint8 [1,8,2], a 1x1 kernel, no
 * padding, PART_KERNEL_FIRST, block [2,4,16]. Region 0 holds the input,
 * MLW weights [[1,2],[3,-1]] at byte 16 and biases [3,5] at byte 48.
 * Scales are 1, shifts and zero points 0. Region 1 holds the output. */
static const uint32_t conv[] = {
    0x00000123,
    0x0000010f,
    0x00004000,
    0x00000000,
    0x00004001,
    0x00000000,
    0x00004002,
    0x00000000,
    0x00004003,
    0x00000000,
    0x0000010b,
    0x0000010c,
    0x0007010a,
    0x00010104,
    0x00004006,
    0x00000001,
    0x00004005,
    0x00000010,
    0x00004004,
    0x00000002,
    0x00000109,
    0x00000105,
    0x00000107,
    0x00000100,
    0x00000101,
    0x00000103,
    0x00000102,
    0x0001011f,
    0x00004010,
    0x00000000,
    0x00004011,
    0x00000000,
    0x00004012,
    0x00000000,
    0x00004013,
    0x00000000,
    0x0000011b,
    0x0000011c,
    0x0007011a,
    0x00000112,
    0x00070111,
    0x00010113,
    0x00004016,
    0x00000001,
    0x00004015,
    0x00000010,
    0x00004014,
    0x00000002,
    0x00000118,
    0x00000114,
    0x00000121,
    0x00000120,
    0x00040122,
    0x00000128,
    0x00004020,
    0x00000010,
    0x00004021,
    0x00000020,
    0x00000129,
    0x00004022,
    0x00000030,
    0x00004023,
    0x00000020,
    0x00000125,
    0x00000126,
    0x00ff0127,
    0x00010116,
    0x00030115,
    0x000f0117,
    0x000a010d,
    0x001e012d,
    0x00000124,
    0x0000012f,
    0x00000002,
    0xffff0000,
};

static const uint8_t parameters[] = {
    16,
    0,
    92,
    49,
    98,
    78,
    252,
    112,
    12,
    0,
    112,
    254,
    255,
    253,
    255,
    241,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    255,
    3,
    0,
    0,
    0,
    0,
    1,
    0,
    0,
    0,
    0,
    5,
    0,
    0,
    0,
    0,
    1,
    0,
    0,
    0,
    0,
};

#define CHECK(expr)                                                    \
    do {                                                               \
        if (!(expr)) {                                                 \
            printf("ETHOSU_FAILED line %d (%s), errno %d\n", __LINE__, \
                   #expr, errno);                                      \
            return -1;                                                 \
        }                                                              \
    } while (0)

static int run(int fd, const struct drm_ethosu_job* buffers,
               const uint32_t* stream, uint32_t size) {
    struct drm_ethosu_cmdstream_bo_create commands = {
        .size = size,
        .data = (uintptr_t)stream,
    };
    struct drm_ethosu_job job = *buffers;
    struct drm_ethosu_submit submit = {.jobs = (uintptr_t)&job, .job_count = 1};
    struct drm_ethosu_bo_wait wait = {
        .handle = job.region_bo_handles[1],
        .timeout_ns = INT64_MAX,
    };

    CHECK(!ioctl(fd, DRM_IOCTL_ETHOSU_CMDSTREAM_BO_CREATE, &commands));
    job.cmd_bo = commands.handle;
    CHECK(!ioctl(fd, DRM_IOCTL_ETHOSU_SUBMIT, &submit));
    CHECK(!ioctl(fd, DRM_IOCTL_ETHOSU_BO_WAIT, &wait));
    return 0;
}

static int test(void) {
    struct drm_ethosu_npu_info info = {0};
    struct drm_ethosu_dev_query query = {
        .type = DRM_ETHOSU_DEV_QUERY_NPU_INFO,
        .size = sizeof(info),
        .pointer = (uintptr_t)&info,
    };
    struct drm_ethosu_job job = {0};
    uint8_t* data[2];

    CHECK(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
    int fd = open("/dev/accel/accel0", O_RDWR);
    CHECK(fd >= 0);
    CHECK(!ioctl(fd, DRM_IOCTL_ETHOSU_DEV_QUERY, &query));
    CHECK(info.id == 0x10066001 && (info.config & 15) == 8);
    for (int i = 0; i < 2; i++) {
        struct drm_ethosu_bo_create bo = {.size = 4096};

        CHECK(!ioctl(fd, DRM_IOCTL_ETHOSU_BO_CREATE, &bo));
        job.region_bo_handles[i] = bo.handle;
        struct drm_ethosu_bo_mmap_offset map = {.handle = bo.handle};
        CHECK(!ioctl(fd, DRM_IOCTL_ETHOSU_BO_MMAP_OFFSET, &map));
        data[i] = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, map.offset);
        CHECK(data[i] != MAP_FAILED);
    }
    for (int i = 0; i < 16; i++) {
        data[0][i] = i + 1;
    }
    CHECK(!run(fd, &job, copy, sizeof(copy)));
    CHECK(!memcmp(data[1], data[0], 16));
    puts("AEMU_ETHOSU_DMA_OK");
    memcpy(data[0] + 16, parameters, sizeof(parameters));
    CHECK(!run(fd, &job, conv, sizeof(conv)));
    for (int i = 0; i < 16; i += 2) {
        int a = i + 1, b = i + 2;
        CHECK(data[1][i] == a + 2 * b + 3);
        CHECK(data[1][i + 1] == 3 * a - b + 5);
    }
    puts("AEMU_ETHOSU_CONV_OK");
    for (int i = 0; i < 2; i++) {
        CHECK(!munmap(data[i], 4096));
    }
    CHECK(!close(fd));
    return 0;
}

int main(void) {
    if (!test()) {
        puts("AEMU_INIT_OK");
    }
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    return 1;
}
