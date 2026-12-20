#define _GNU_SOURCE
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "abi.h"
#include "uaccess.h"
#include "syscall-nr.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

/* i386 multiplexes the original socket operations through socketcall.
 * Unpack only the arguments used, then use the direct syscall path. */
static int decode_socketcall(CPUState* cpu, unsigned call, uint64_t addr,
                             LinuxSyscall* op, uint64_t out[6]) {
    static const struct {
        LinuxSyscall op;
        unsigned count;
    } calls[] = {
        [1] = {SC_SOCKET, 3},
        [2] = {SC_BIND, 3},
        [3] = {SC_CONNECT, 3},
        [4] = {SC_LISTEN, 2},
        [5] = {SC_ACCEPT, 3},
        [6] = {SC_GETSOCKNAME, 3},
        [7] = {SC_GETPEERNAME, 3},
        [8] = {SC_SOCKETPAIR, 4},
        [9] = {SC_SENDTO, 4},
        [10] = {SC_RECVFROM, 4},
        [11] = {SC_SENDTO, 6},
        [12] = {SC_RECVFROM, 6},
        [13] = {SC_SHUTDOWN, 2},
        [14] = {SC_SETSOCKOPT, 5},
        [15] = {SC_GETSOCKOPT, 5},
        [16] = {SC_SENDMSG, 3},
        [17] = {SC_RECVMSG, 3},
        [18] = {SC_ACCEPT4, 4},
    };
    if (!call || call >= ARRAY_SIZE(calls)) {
        return -EINVAL;
    }
    *op = calls[call].op;
    return linux_user_args32(cpu, addr, out, calls[call].count);
}

/* All supported Linux targets use the host's little-endian sockaddr and
 * socklen_t layout. Pass only checked buffers, never guest pointers. */
static int socket_buffer(CPUState* cpu, uint64_t addr, socklen_t len, bool write, void** host) {
    if ((int)len < 0) {
        return -EINVAL;
    }
    return linux_user_buffer(cpu, addr, len, write, host) ? 0 : -EFAULT;
}

static int64_t message(CPUState* cpu, int fd, uint64_t addr, int flags, bool abi32, bool send) {
    unsigned width = abi32 ? 4 : 8;
    uint8_t raw[56];
    if (!copy_from_user(cpu, raw, addr, abi32 ? 28 : 56)) {
        return -EFAULT;
    }
    uint64_t name = ldn_le_p(raw, width);
    uint64_t iov = ldn_le_p(raw + 2 * width, width);
    uint64_t count = ldn_le_p(raw + 3 * width, width);
    if (ldn_le_p(raw + 5 * width, width)) {
        return -EOPNOTSUPP; /* Ancillary data needs its own ABI translation. */
    }
    struct msghdr msg = {0};
    if (name) {
        msg.msg_namelen = ldl_le_p(raw + width);
        int ret = socket_buffer(cpu, name, msg.msg_namelen, !send, &msg.msg_name);
        if (ret) {
            return ret;
        }
    }
    int n = linux_user_import_iov(cpu, &msg.msg_iov, iov, count, abi32, send);
    if (n < 0) {
        return n;
    }
    msg.msg_iovlen = n;
    ssize_t result = send ? sendmsg(fd, &msg, flags) : recvmsg(fd, &msg, flags);
    if (result < 0) {
        result = -errno;
    } else if (!send) {
        uint32_t namelen = htole32(msg.msg_namelen), out_flags = htole32(msg.msg_flags);
        if ((name && !copy_to_user(cpu, addr + width, &namelen, 4)) ||
            !copy_to_user(cpu, addr + 6 * width, &out_flags, 4)) {
            result = -EFAULT;
        }
    }
    free(msg.msg_iov);
    return result;
}

/* Limit forwarding to socket options with an ABI-independent layout. */
static bool supported_option(int level, int opt) {
    switch (level) {
    case SOL_SOCKET:
        switch (opt) {
        case SO_TYPE:
        case SO_DOMAIN:
        case SO_PROTOCOL:
        case SO_ACCEPTCONN:
        case SO_REUSEADDR:
        case SO_REUSEPORT:
        case SO_KEEPALIVE:
        case SO_BROADCAST:
        case SO_RCVBUF:
        case SO_SNDBUF:
        case SO_RCVLOWAT:
        case SO_SNDLOWAT:
        case SO_ERROR:
        case SO_LINGER:
        case SO_PEERCRED:
            return true;
        }
        return false;
    case IPPROTO_IP:
        return opt == IP_TTL || opt == IP_TOS;
    case IPPROTO_IPV6:
        return opt == IPV6_V6ONLY;
    case IPPROTO_TCP:
        return opt == TCP_NODELAY || opt == TCP_KEEPIDLE || opt == TCP_KEEPINTVL ||
               opt == TCP_KEEPCNT || opt == TCP_MAXSEG;
    default:
        return false;
    }
}

/* These operations return a variable-sized address or option. socklen_t
 * is a 32-bit input/output value even on the 64-bit guest ABIs. */
static int64_t socket_output(CPUState* cpu, LinuxSyscall op, const uint64_t args[6],
                             uint64_t addr, uint64_t length, void* payload) {
    int fd = args[0];
    void* buf = NULL;
    socklen_t size = 0;
    if (!addr && (op == SC_ACCEPT || op == SC_ACCEPT4 || op == SC_RECVFROM)) {
        length = 0;
    } else {
        uint32_t raw;
        if (!copy_from_user(cpu, &raw, length, sizeof(raw))) {
            return -EFAULT;
        }
        size = le32toh(raw);
        int error = socket_buffer(cpu, addr, size, true, &buf);
        if (error) {
            return error;
        }
    }
    ssize_t result;
    switch (op) {
    case SC_ACCEPT:
    case SC_ACCEPT4:
        result = accept4(fd, buf, &size, op == SC_ACCEPT4 ? args[3] : 0);
        break;
    case SC_GETSOCKNAME:
        result = getsockname(fd, buf, &size);
        break;
    case SC_GETPEERNAME:
        result = getpeername(fd, buf, &size);
        break;
    case SC_GETSOCKOPT:
        result = getsockopt(fd, args[1], args[2], buf, &size);
        break;
    case SC_RECVFROM:
        result = recvfrom(fd, payload, args[2], args[3], buf, &size);
        break;
    default:
        abort();
    }
    if (result < 0) {
        return -errno;
    }
    uint32_t raw = htole32(size);
    if (length && !copy_to_user(cpu, length, &raw, sizeof(raw))) {
        if (op == SC_ACCEPT || op == SC_ACCEPT4) {
            close(result);
        }
        return -EFAULT;
    }
    return result;
}

int64_t linux_user_socket(CPUState* cpu, LinuxSyscall op, const uint64_t args[6], bool abi32) {
    uint64_t decoded[6] = {0};
    if (op == SC_SOCKETCALL) {
        int error = decode_socketcall(cpu, args[0], args[1], &op, decoded);
        if (error) {
            return error;
        }
        args = decoded;
    }

    int fd = args[0];
    uint64_t b = args[1], c = args[2], d = args[3], e = args[4], f = args[5];
    void *buf, *address = NULL;
    int error;
    switch (op) {
    case SC_SOCKET:
        return host_result(socket(fd, b, c));
    case SC_SOCKETPAIR: {
        int pair[2];
        if (socketpair(fd, b, c, pair) < 0) {
            return -errno;
        }
        return linux_user_fd_pair(cpu, d, pair);
    }
    case SC_LISTEN:
        return host_result(listen(fd, b));
    case SC_SHUTDOWN:
        return host_result(shutdown(fd, b));
    case SC_SENDMSG:
    case SC_RECVMSG:
        return message(cpu, fd, b, c, abi32, op == SC_SENDMSG);
    case SC_BIND:
    case SC_CONNECT:
        error = socket_buffer(cpu, b, c, false, &address);
        if (error) {
            return error;
        }
        return host_result(op == SC_BIND ? bind(fd, address, c) : connect(fd, address, c));
    case SC_SETSOCKOPT:
    case SC_GETSOCKOPT:
        if (!supported_option(b, c)) {
            return -ENOPROTOOPT;
        }
        if (op == SC_GETSOCKOPT) {
            return socket_output(cpu, op, args, d, e, NULL);
        }
        error = socket_buffer(cpu, d, e, false, &buf);
        return error ? error : host_result(setsockopt(fd, b, c, buf, e));
    case SC_SENDTO:
    case SC_RECVFROM:
        if (!linux_user_buffer(cpu, b, c, op == SC_RECVFROM, &buf)) {
            return -EFAULT;
        }
        if (op == SC_RECVFROM) {
            return socket_output(cpu, op, args, e, f, buf);
        }
        if (e) {
            error = socket_buffer(cpu, e, f, false, &address);
            if (error) {
                return error;
            }
        }
        return host_result(sendto(fd, buf, c, d, address, f));
    case SC_GETSOCKNAME:
    case SC_GETPEERNAME:
    case SC_ACCEPT:
    case SC_ACCEPT4:
        return socket_output(cpu, op, args, b, c, NULL);
    default:
        return -ENOSYS;
    }
}
