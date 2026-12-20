/* Single-CPU guest checks for simultaneous VirtIO-MMIO devices. */
#include <nolibc.h>
#include <linux/if_packet.h>
#include <linux/reboot.h>
#include <linux/rtc.h>
#include <linux/sockios.h>
#include <stdbool.h>

enum {
    LINUX_AF_INET = 2,
    LINUX_AF_PACKET = 17,
    LINUX_SOCK_STREAM = 1,
    LINUX_SOCK_DGRAM = 2,
    LINUX_IFF_UP = 1,
    LINUX_RTF_UP = 1,
    LINUX_RTF_GATEWAY = 2,
};

struct IPv4Address {
    uint16_t family, port;
    uint8_t address[4], padding[8];
};

/* The common ifreq fields used by SIOCGIFINDEX and SIOCSIFFLAGS. Reserve
 * enough space for the largest union in the 32- and 64-bit Linux ABIs. */
struct InterfaceRequest {
    char name[16];
    union {
        int index;
        short flags;
        struct IPv4Address address;
        uint8_t reserved[24];
    };
};

/* The native Linux rtentry layout for SIOCADDRT. */
struct IPv4Route {
    unsigned long pad1;
    struct IPv4Address destination, gateway, netmask;
    unsigned short flags;
    short pad2;
    unsigned long pad3;
    void* pad4;
    short metric;
    char* device;
    unsigned long mtu, window;
    unsigned short irtt;
};

static int contents(const char* path, const char* expected) {
    char data[64];
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    size_t size = strlen(expected);
    ssize_t count = read(fd, data, size);
    close(fd);
    return count == size && !memcmp(data, expected, size) ? 0 : -1;
}

static int check_rtc(void) {
    /* The PC may register its CMOS RTC first. Select the VirtIO child. */
    mkdir("/sys", 0755);
    if (mount("sysfs", "/sys", "sysfs", 0, NULL)) {
        return -1;
    }
    const char* path;
    if (access("/sys/bus/virtio/devices/virtio0/rtc/rtc0", F_OK) == 0) {
        path = "/dev/rtc0";
    } else if (access("/sys/bus/virtio/devices/virtio0/rtc/rtc1", F_OK) == 0) {
        path = "/dev/rtc1";
    } else {
        return -1;
    }
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        return -1;
    }
    int ret = -1;
    struct rtc_time first, next;
    if (ioctl(fd, RTC_RD_TIME, &first) == 0 && sleep(2) == 0 &&
        ioctl(fd, RTC_RD_TIME, &next) == 0 && first.tm_sec != next.tm_sec &&
        ioctl(fd, RTC_SET_TIME, &next) < 0 && errno == EINVAL) {
        printf("AEMU_RTC_DATE=%04d-%02d-%02d\n", next.tm_year + 1900, next.tm_mon + 1, next.tm_mday);
        ret = 0;
    }
    close(fd);
    return ret;
}

static int check_entropy(void) {
    uint8_t bytes[32];
    int fd = open("/dev/hwrng", O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    ssize_t count = read(fd, bytes, sizeof(bytes));
    close(fd);
    return count == sizeof(bytes) ? 0 : -1;
}

static int check_writable_share(void) {
    static const char saved[] = "virtio guest wrote\n";
    static const char payload[] = "virtio guest wrote\ndiscard";
    if (mkdir("/share/staging", 0755)) {
        return -1;
    }
    int fd = open("/share/staging/draft", O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        return -1;
    }
    bool failed = write(fd, payload, sizeof(payload) - 1) != sizeof(payload) - 1 ||
                  syscall(__NR_ftruncate, fd, sizeof(saved) - 1) || fsync(fd);
    close(fd);
    if (failed) {
        return -1;
    }
    int dir = open("/share/staging", O_RDONLY | O_DIRECTORY);
    if (dir < 0) {
        return -1;
    }
    failed = syscall(__NR_renameat2, AT_FDCWD, "/share/staging", AT_FDCWD, "/share/moved", 0) ||
             syscall(__NR_renameat2, dir, "draft", AT_FDCWD, "/share/result", 0) ||
             rmdir("/share/moved");
    close(dir);
    if (failed) {
        return -1;
    }
    return contents("/share/result", saved);
}

static int check_share(bool writable) {
    if (mkdir("/share", 0755) ||
        mount("host", "/share", "9p", 0, "trans=virtio,version=9p2000.L,access=any")) {
        return -1;
    }
    if (contents("/share/sub/message", "virtio shared file\n") ||
        contents("/share/link", "virtio shared file\n")) {
        return -1;
    }
    if (writable) {
        if (check_writable_share()) {
            return -1;
        }
    } else {
        int fd = open("/share/sub/message", O_RDONLY | O_CREAT, 0644);
        if (fd < 0) {
            return -1;
        }
        close(fd);
        fd = open("/share/sub/message", O_WRONLY | O_TRUNC);
        if (fd >= 0) {
            close(fd);
            return -1;
        }
        if (errno != EROFS || mkdir("/share/forbidden", 0755) == 0 || errno != EROFS) {
            return -1;
        }
    }
    int outside = open("/share/outside-link", O_RDONLY);
    if (outside >= 0) {
        close(outside);
        return -1;
    }
    char entries[512];
    int fd = open("/share", O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        return -1;
    }
    long count = syscall(__NR_getdents64, fd, entries, sizeof(entries));
    close(fd);
    return count > 0 ? umount2("/share", 0) : -1;
}

static int write_contents(const char* path, int flags, const char* data) {
    int fd = open(path, O_WRONLY | flags, 0644);
    if (fd < 0) {
        return -1;
    }
    size_t length = strlen(data);
    bool failed = write(fd, data, length) != length || fsync(fd);
    close(fd);
    return failed ? -1 : 0;
}

static int check_multiple_devices(void) {
    bool first_is_readonly = contents("/dev/vda", "first raw disk") == 0;
    const char* readonly = first_is_readonly ? "/dev/vda" : "/dev/vdb";
    const char* writable = first_is_readonly ? "/dev/vdb" : "/dev/vda";
    if (contents(readonly, "first raw disk") || contents(writable, "second raw disk")) {
        puts("cannot read both disk backends");
        return -1;
    }
    int fd = open(readonly, O_WRONLY);
    if (fd >= 0) {
        ssize_t written = write(fd, "blocked", 7);
        close(fd);
        if (written >= 0) {
            puts("read-only disk accepted a write");
            return -1;
        }
    }
    if (write_contents(writable, 0, "second disk written\n")) {
        puts("cannot write the second disk");
        return -1;
    }

    const char* options = "trans=virtio,version=9p2000.L,access=any";
    if (mkdir("/src", 0755) || mkdir("/out", 0755) ||
        mount("src", "/src", "9p", 0, options) || mount("out", "/out", "9p", 0, options) ||
        contents("/src/message", "first exported directory\n") ||
        contents("/out/message", "second exported directory\n")) {
        puts("cannot mount or read both 9p exports");
        return -1;
    }
    fd = open("/src/message", O_WRONLY | O_TRUNC);
    if (fd >= 0) {
        close(fd);
        puts("read-only 9p export accepted an open for writing");
        return -1;
    }
    if (errno != EROFS || write_contents("/out/result", O_CREAT | O_EXCL, "second export written\n")) {
        puts("unexpected write permissions on the 9p exports");
        return -1;
    }
    return umount2("/out", 0) || umount2("/src", 0) ? -1 : 0;
}

static int bring_interface_up(int fd, struct InterfaceRequest* iface) {
    if (syscall(__NR_ioctl, fd, SIOCGIFFLAGS, iface) < 0) {
        return -1;
    }
    iface->flags |= LINUX_IFF_UP;
    return syscall(__NR_ioctl, fd, SIOCSIFFLAGS, iface);
}

static int check_packet_socket(void) {
    static const char request[] = "aemu-virtio-request";
    static const char reply[] = "aemu-virtio-reply";
    unsigned protocol = __builtin_bswap16(0x88b5);
    int fd = syscall(__NR_socket, LINUX_AF_PACKET, LINUX_SOCK_DGRAM, protocol);
    if (fd < 0) {
        return -1;
    }
    struct InterfaceRequest iface = {.name = "eth0"};
    if (bring_interface_up(fd, &iface) < 0 ||
        syscall(__NR_ioctl, fd, SIOCGIFINDEX, &iface) < 0) {
        return -1;
    }
    struct sockaddr_ll addr = {
        .sll_family = LINUX_AF_PACKET,
        .sll_protocol = protocol,
        .sll_ifindex = iface.index,
        .sll_halen = 6,
        .sll_addr = {255, 255, 255, 255, 255, 255},
    };
    if (syscall(__NR_bind, fd, &addr, sizeof(addr)) ||
        syscall(__NR_sendto, fd, request, sizeof(request) - 1, 0, &addr, sizeof(addr)) !=
            sizeof(request) - 1) {
        return -1;
    }
    char data[64];
    long count = syscall(__NR_recvfrom, fd, data, sizeof(data), 0, NULL, NULL);
    close(fd);
    return count >= (long)sizeof(reply) - 1 && !memcmp(data, reply, sizeof(reply) - 1) ? 0 : -1;
}

static int configure_ipv4(void) {
    int fd = syscall(__NR_socket, LINUX_AF_INET, LINUX_SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
    struct InterfaceRequest iface = {
        .name = "eth0",
        .address = {.family = LINUX_AF_INET, .address = {10, 0, 2, 15}},
    };
    int status = syscall(__NR_ioctl, fd, SIOCSIFADDR, &iface);
    if (!status) {
        iface.address = (struct IPv4Address){
            .family = LINUX_AF_INET,
            .address = {255, 255, 255, 0},
        };
        status = syscall(__NR_ioctl, fd, SIOCSIFNETMASK, &iface);
    }
    if (!status) {
        status = bring_interface_up(fd, &iface);
    }
    if (!status) {
        struct IPv4Route route = {
            .destination = {.family = LINUX_AF_INET},
            .netmask = {.family = LINUX_AF_INET},
            .gateway = {.family = LINUX_AF_INET, .address = {10, 0, 2, 2}},
            .flags = LINUX_RTF_UP | LINUX_RTF_GATEWAY,
            .device = iface.name,
        };
        status = syscall(__NR_ioctl, fd, SIOCADDRT, &route);
    }
    close(fd);
    return status;
}

static int connect_ipv4(const char* address, const char* port, int type) {
    struct IPv4Address addr = {.family = LINUX_AF_INET};
    for (unsigned i = 0; i < 4; i++) {
        char* end;
        unsigned long octet = strtoul(address, &end, 10);
        if (end == address || octet > 255 || *end != (i == 3 ? 0 : '.')) {
            return -1;
        }
        addr.address[i] = octet;
        address = end + 1;
    }
    char* end;
    unsigned long number = strtoul(port, &end, 10);
    if (end == port || *end || !number || number > 65535) {
        return -1;
    }
    addr.port = __builtin_bswap16(number);
    int fd = syscall(__NR_socket, LINUX_AF_INET, type, 0);
    if (fd >= 0 && syscall(__NR_connect, fd, &addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int exchange(const char* host, const char* port, int type,
                    const char* request, const char* reply) {
    int fd = connect_ipv4(host, port, type);
    if (fd < 0) {
        return -1;
    }
    size_t request_size = strlen(request), reply_size = strlen(reply);
    size_t sent = 0, received = 0;
    char data[128];
    while (sent < request_size) {
        ssize_t n = write(fd, request + sent, request_size - sent);
        if (n <= 0) {
            close(fd);
            return -1;
        }
        sent += n;
    }
    while (received < reply_size && received < sizeof(data)) {
        ssize_t n = read(fd, data + received, sizeof(data) - received);
        if (n <= 0) {
            break;
        }
        received += n;
        if (type == LINUX_SOCK_DGRAM) {
            break;
        }
    }
    close(fd);
    return received == reply_size && !memcmp(data, reply, reply_size) ? 0 : -1;
}

static int check_network(int argc, char** argv) {
    if (!argc) {
        return check_packet_socket();
    }
    if (argc != 5 || strcmp(argv[0], "aemu-net-user") || configure_ipv4()) {
        return -1;
    }
    const char* host = argv[1];
    if (exchange(host, argv[2], LINUX_SOCK_DGRAM, "virtio udp request", "virtio udp reply")) {
        puts("AEMU_VIRTIO_UDP_FAILED");
        return -1;
    }
    puts("AEMU_VIRTIO_UDP_OK");
    if (exchange(host, argv[3], LINUX_SOCK_STREAM, "virtio tcp request", "virtio tcp reply")) {
        puts("AEMU_VIRTIO_TCP_FAILED");
        return -1;
    }
    puts("AEMU_VIRTIO_TCP_OK");
    if (exchange(host, argv[4], LINUX_SOCK_STREAM, "GET /health HTTP/1.0\r\n\r\n",
                 "HTTP/1.0 200 OK\r\nContent-Length: 18\r\nConnection: close\r\n\r\nvirtio http reply\n")) {
        puts("AEMU_VIRTIO_HTTP_FAILED");
        return -1;
    }
    puts("AEMU_VIRTIO_HTTP_OK");
    return 0;
}

int main(int argc, char** argv) {
    bool writable = argc > 1 && !strcmp(argv[1], "aemu-share-rw");
    unsigned first = writable ? 2 : 1;
    if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL)) {
        puts("AEMU_VIRTIO_DEVTMPFS_FAILED");
    } else if (argc > 1 && !strcmp(argv[1], "aemu-rtc")) {
        puts(check_rtc() ? "AEMU_RTC_FAILED" : "AEMU_INIT_OK");
    } else if (argc > 1 && !strcmp(argv[1], "aemu-multi")) {
        puts(check_multiple_devices() ? "AEMU_VIRTIO_MULTI_FAILED" : "AEMU_VIRTIO_MULTI_OK");
    } else if (contents("/dev/vda", "virtio disk fixture")) {
        puts("AEMU_VIRTIO_DISK_FAILED");
    } else if (check_entropy()) {
        puts("AEMU_VIRTIO_RNG_FAILED");
    } else if (check_share(writable)) {
        puts("AEMU_VIRTIO_9P_FAILED");
    } else if (check_network(argc - first, argv + first)) {
        puts("AEMU_VIRTIO_NET_FAILED");
    } else {
        puts("AEMU_VIRTIO_OK");
    }
    reboot(LINUX_REBOOT_CMD_POWER_OFF);
    return 1;
}
