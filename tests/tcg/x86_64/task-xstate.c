/* Build as /init for a v3 system guest. Waiting for the child forces a real
 * guest context switch after fork. Each task dirties both halves of YMM12. */
#include <nolibc.h>

static void set_marker(unsigned v) {
#if XSTATE_LEVEL == 3
    asm volatile("vmovd %0, %%xmm12; vpbroadcastd %%xmm12, %%ymm12"
                 : : "r"(v) : "xmm12");
#else
    asm volatile("movd %0, %%xmm12; pshufd $0, %%xmm12, %%xmm12"
                 : : "r"(v) : "xmm12");
#endif
}

static int has_marker(unsigned value) {
#if XSTATE_LEVEL == 3
    unsigned lanes[8];
    asm volatile("vmovdqu %%ymm12, %0" : "=m"(lanes));
#else
    unsigned lanes[4];
    asm volatile("movdqu %%xmm12, %0" : "=m"(lanes));
#endif
    for (unsigned i = 0; i < sizeof(lanes) / sizeof(lanes[0]); ++i) {
        if (lanes[i] != value) {
            return 0;
        }
    }
    return 1;
}

int main(void) {
    int status = 0;
    set_marker(0x12345678);
    pid_t pid = fork();
    if (pid == 0) {
        if (!has_marker(0x12345678)) {
            return 2;
        }
        set_marker(0x87654321);
        if (getpid() == 1 || !has_marker(0x87654321)) {
            return 3;
        }
        return 0;
    }
    if (pid < 0 || waitpid(pid, &status, 0) != pid || status != 0 ||
        !has_marker(0x12345678)) {
        write(1, "xstate failed\n", 14);
        return 1;
    }
    write(1, "AEMU_XSTATE_OK\n", 15);
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    return 1;
}
