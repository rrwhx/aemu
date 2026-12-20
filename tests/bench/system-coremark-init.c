/* PID 1 for a Linux guest with a static /coremark in its initramfs. */
#include <nolibc.h>

int main(int argc, char** argv, char** envp) {
    int status = -1;
    if (getpid() != 1) {
        return 1;
    }
    /* Linux can pass unrecognized boot parameters to PID 1 before "--". */
    if (argc < 2 || atoi(argv[argc - 1]) <= 0) {
        puts("AEMU_COREMARK_FAILED: expected an iteration count");
        reboot(LINUX_REBOOT_CMD_POWER_OFF);
        return 1;
    }
    char* args[] = {"/coremark", "0x3415", "0x3415", "0x66", argv[argc - 1],
                    "7", "1", "2000", NULL};

    puts("AEMU_COREMARK_START");
    pid_t child = fork();
    if (child == 0) {
        execve(args[0], args, envp);
        perror("/coremark");
        _exit(127);
    }
    if (child > 0 && waitpid(child, &status, 0) == child &&
        WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        puts("AEMU_COREMARK_END");
    } else {
        printf("AEMU_COREMARK_FAILED (wait status %#x)\n", status);
    }
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    return 1;
}
