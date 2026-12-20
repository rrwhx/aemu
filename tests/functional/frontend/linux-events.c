/* Check actual libc layouts on ILP32 and LP64, including packed x86 epoll events. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <sched.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr)          \
    do {                     \
        if (!(expr))         \
            return __LINE__; \
    } while (0)

static int check_waits(void) {
    struct timespec zero = {0}, before, after, delay = {0, 1000000};
    CHECK(clock_getres(CLOCK_MONOTONIC, &before) == 0);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
    CHECK(nanosleep(&delay, NULL) == 0);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
    CHECK((after.tv_sec - before.tv_sec) * 1000000000LL +
              after.tv_nsec - before.tv_nsec >=
          delay.tv_nsec);
    CHECK(clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &before, NULL) == 0);
    delay.tv_nsec = 1000000000;
    CHECK(nanosleep(&delay, NULL) == -1 && errno == EINVAL);
    int word = 1;
    CHECK(syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) == 0);
    CHECK(syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0) == -1 &&
          errno == EAGAIN);
    CHECK(syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, &zero, NULL, 0) == -1 &&
          errno == ETIMEDOUT);
    CHECK(syscall(SYS_futex, &word, FUTEX_WAIT_BITSET_PRIVATE, 1, &before, NULL, 1) == -1 &&
          errno == ETIMEDOUT);
    CHECK(syscall(SYS_futex, &word, FUTEX_WAKE_BITSET_PRIVATE, 1, NULL, NULL, 0) == -1 &&
          errno == EINVAL);
    CHECK(syscall(SYS_futex, (char*)&word + 1, FUTEX_WAKE, 1, NULL, NULL, 0) == -1 &&
          errno == EINVAL);
    CHECK(syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, 1, NULL, NULL, 0) == -1 &&
          errno == EDEADLK);
    cpu_set_t cpus;
    CHECK(sched_getaffinity(0, sizeof(cpus), &cpus) == 0 && CPU_ISSET(0, &cpus));
    CHECK(sched_yield() == 0);
    return 0;
}

static int check_events(int counted) {
    int ep = epoll_create1(EPOLL_CLOEXEC);
    int ev = eventfd(2, EFD_NONBLOCK);
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    CHECK(ep >= 0 && ev >= 0 && timer >= 0);
    uint64_t value, tag = UINT64_C(0x12345678abcdef01);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = tag}, out[2];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ev, &event) == 0);
    CHECK(epoll_pwait(ep, out, 2, 0, NULL) == 1);
    CHECK(out[0].data.u64 == tag && out[0].events == EPOLLIN);
    CHECK(read(ev, &value, 8) == 8 && value == 2);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, ev, NULL) == 0);
    struct timespec before, after;
    struct timeval wait = {0, 1000};
    CHECK(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
    CHECK(epoll_wait(ep, out, 2, 1) == 0);
    CHECK(poll(NULL, 0, 1) == 0);
    CHECK(select(0, NULL, NULL, NULL, &wait) == 0);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
    CHECK((after.tv_sec - before.tv_sec) * 1000000000LL +
              after.tv_nsec - before.tv_nsec >=
          3000000);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, timer, &event) == 0);
    struct itimerspec it = {.it_value = {0, 1000000}}, old;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &before) == 0);
    CHECK(timerfd_settime(timer, 0, &it, &old) == 0);
    CHECK(old.it_value.tv_sec == 0 && old.it_value.tv_nsec == 0);
    CHECK(epoll_wait(ep, out, 2, 1000) == 1 && out[0].data.u64 == tag);
    CHECK(read(timer, &value, 8) == 8 && value == 1);
    CHECK(timerfd_gettime(timer, &old) == 0 && old.it_value.tv_nsec == 0);
    /* CPU counters can be deterministic independently of Linux clocks. */
    CHECK(clock_gettime(CLOCK_MONOTONIC, &after) == 0);
    it.it_value = after;
    if (counted) {
        CHECK(timerfd_settime(timer, TFD_TIMER_ABSTIME, &it, NULL) == -1 && errno == EOPNOTSUPP);
    } else {
        CHECK((after.tv_sec - before.tv_sec) * 1000000000LL +
                  after.tv_nsec - before.tv_nsec >=
              1000000);
        CHECK(timerfd_settime(timer, TFD_TIMER_ABSTIME, &it, NULL) == 0);
        CHECK(clock_gettime(CLOCK_REALTIME, &after) == 0 && after.tv_sec > 0);
    }
    CHECK(!close(timer) && !close(ev) && !close(ep));
    return 0;
}

static int check_sockets(void) {
    int fd[2], type = -1;
    socklen_t size = sizeof(type);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    CHECK(getsockopt(fd[0], SOL_SOCKET, SO_TYPE, &type, &size) == 0 &&
          type == SOCK_STREAM && size == sizeof(type));
    struct sockaddr_storage addr;
    size = sizeof(addr);
    CHECK(getsockname(fd[1], (struct sockaddr*)&addr, &size) == 0 && addr.ss_family == AF_UNIX);
    CHECK(send(fd[0], "a", 1, 0) == 1);
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(fd[1], &readfds);
    struct timespec zero = {0};
    CHECK(pselect(fd[1] + 1, &readfds, NULL, NULL, &zero, NULL) == 1 &&
          FD_ISSET(fd[1], &readfds));
    char bytes[3];
    CHECK(recv(fd[1], bytes, 1, 0) == 1 && bytes[0] == 'a');
    struct timeval timeout = {0};
    CHECK(select(fd[1] + 1, &readfds, NULL, NULL, &timeout) == 0 &&
          !FD_ISSET(fd[1], &readfds));
    struct iovec v[] = {{"xy", 2}, {"z", 1}};
    struct msghdr msg = {.msg_iov = v, .msg_iovlen = 2};
    CHECK(sendmsg(fd[0], &msg, 0) == 3);
    v[0].iov_base = bytes;
    v[1].iov_base = bytes + 2;
    CHECK(recvmsg(fd[1], &msg, 0) == 3 && !msg.msg_flags);
    CHECK(bytes[0] == 'x' && bytes[1] == 'y' && bytes[2] == 'z');
    CHECK(shutdown(fd[0], SHUT_WR) == 0 && recv(fd[1], bytes, 1, 0) == 0);
    CHECK(!close(fd[0]) && !close(fd[1]));
    return 0;
}

int main(int argc, char** argv) {
    int ret = check_waits();
    if (!ret) {
        ret = check_events(argc > 1);
    }
    return ret ? ret : check_sockets();
}
