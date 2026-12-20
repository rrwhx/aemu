/* Static PID 1 for the optional Linux VirtIO integration test. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/vm_sockets.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>

#define CHECK(condition)        \
    do {                        \
        if (!(condition)) {     \
            perror(#condition); \
            goto stop;          \
        }                       \
    } while (0)

static int exchange(int fd, const char* msg) {
    char buffer[32];
    size_t n = strlen(msg);
    if (write(fd, msg, n) != n) {
        return 0;
    }
    size_t done = 0;
    while (done < n) {
        ssize_t len = read(fd, buffer + done, n - done);
        if (len <= 0) {
            return 0;
        }
        done += len;
    }
    return !memcmp(buffer, msg, n);
}

static int network(void) {
    int tcp = socket(AF_INET, SOCK_STREAM, 0);
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq request = {.ifr_name = "eth0"};
    struct sockaddr_in* addr = (struct sockaddr_in*)&request.ifr_addr;
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = inet_addr("10.0.2.15");
    if (ioctl(tcp, SIOCSIFADDR, &request)) {
        return 0;
    }
    addr->sin_addr.s_addr = inet_addr("255.255.255.0");
    if (ioctl(tcp, SIOCSIFNETMASK, &request)) {
        return 0;
    }
    request.ifr_flags = IFF_UP;
    if (ioctl(tcp, SIOCSIFFLAGS, &request)) {
        return 0;
    }
    struct sockaddr_in server = {.sin_family = AF_INET, .sin_port = htons(12345)};
    if (bind(tcp, (struct sockaddr*)&server, sizeof(server)) || listen(tcp, 1) ||
        bind(udp, (struct sockaddr*)&server, sizeof(server))) {
        return 0;
    }
    puts("AEMU_TCP_READY");
    int fd = accept(tcp, NULL, NULL);
    if (fd < 0 || !exchange(fd, "network")) {
        return 0;
    }
    close(fd);
    close(tcp);
    puts("AEMU_UDP_READY");
    struct sockaddr_in client;
    socklen_t size = sizeof(client);
    char buffer[4];
    if (recvfrom(udp, buffer, 4, 0, (struct sockaddr*)&client, &size) != 4 ||
        memcmp(buffer, "ping", 4) || sendto(udp, "pong", 4, 0, (struct sockaddr*)&client, size) != 4) {
        return 0;
    }
    close(udp);
    return 1;
}

int main(int argc, char** argv) {
    setbuf(stdout, NULL);
    CHECK(!mount("devtmpfs", "/dev", "devtmpfs", 0, NULL));
    int mod = open("/module.ko", O_RDONLY);
    if (mod >= 0) {
        CHECK(!syscall(SYS_finit_module, mod, "", 0));
        close(mod);
        puts("AEMU_MODULE_OK");
    }
    int tty = open("/dev/hvc0", O_RDWR | O_NOCTTY);
    CHECK(tty >= 0);
    struct termios attr;
    CHECK(!tcgetattr(tty, &attr));
    cfmakeraw(&attr);
    CHECK(!tcsetattr(tty, TCSANOW, &attr));
    CHECK(exchange(tty, "console"));
    puts("AEMU_HVC_OK");

    struct sockaddr_vm addr = {
        .svm_family = AF_VSOCK,
        .svm_cid = VMADDR_CID_HOST,
        .svm_port = 1234,
    };
    /* A path-backed service must open a new host stream on reconnect. */
    for (int i = 0; i < 2; ++i) {
        int fd = socket(AF_VSOCK, SOCK_STREAM, 0);
        CHECK(fd >= 0);
        CHECK(!connect(fd, (struct sockaddr*)&addr, sizeof(addr)));
        CHECK(exchange(fd, i ? "reconnect" : "vsock"));
        close(fd);
    }
    puts("AEMU_VSOCK_OK");
    if (argc > 1) {
        CHECK(network());
        puts("AEMU_FORWARD_OK");
    }
    puts("AEMU_INIT_OK");
stop:
    reboot(RB_POWER_OFF);
    return 1;
}
