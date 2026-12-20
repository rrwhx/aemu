#ifndef AEMU_EMU_UTILS_H
#define AEMU_EMU_UTILS_H

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* Wall-clock helpers retained for AEMU tools and callers. */
static inline double emu_seconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return now.tv_sec + now.tv_nsec / 1.0e9;
}

static inline int64_t emu_nanoseconds(void) {
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

extern FILE* logfile;
static inline void qemu_log(const char* fmt, ...) {
    FILE* f = logfile ? logfile : stderr;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
}

#define CPU_LOG_INT (1 << 4)
#define CPU_LOG_EXEC (1 << 5)
#define CPU_LOG_PCALL (1 << 6)
#define CPU_LOG_TB_CPU (1 << 8)
#define CPU_LOG_RESET (1 << 9)
#define LOG_UNIMP (1 << 10)
#define LOG_GUEST_ERROR (1 << 11)
#define CPU_LOG_MMU (1 << 12)
#define CPU_LOG_PAGE (1 << 14)
#define LOG_TRACE (1 << 15)
#define CPU_LOG_TB_FPU (1 << 17)
#define CPU_LOG_PLUGIN (1 << 18)
/* LOG_STRACE is used for user-mode strace logging. */
#define LOG_STRACE (1 << 19)
#define LOG_PER_THREAD (1 << 20)
#define CPU_LOG_TB_VPU (1 << 21)
#define CPU_LOG_TIMER (1 << 22)
#define CPU_LOG_PTW (1 << 23)
#define CPU_LOG_VIRTIO_BLK (1 << 24)
#define CPU_LOG_HISTORY (1 << 25)
#define CPU_LOG_GB100 (1 << 26)
#define CPU_LOG_GB100_CMD (1 << 27)
#define CPU_LOG_BOOT (1 << 28)

extern int qemu_loglevel;
static inline bool qemu_loglevel_mask(int mask) {
    return (qemu_loglevel & mask) != 0;
}

#define qemu_log_mask(MASK, FMT, ...)     \
    do {                                  \
        if (qemu_loglevel_mask(MASK)) {   \
            qemu_log(FMT, ##__VA_ARGS__); \
        }                                 \
    } while (0)

/* AEMU assertion helpers retained for interpreter and accelerator diagnostics. */
#define lsassert(cond)                                                  \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr,                                             \
                    "\033[31m assertion failed in <%s> %s:%d \033[m\n", \
                    __func__, __FILE__, __LINE__);                      \
            abort();                                                    \
        }                                                               \
    } while (0)

#define lsassertm(cond, ...)                                                  \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "\033[31m assertion failed in <%s> %s:%d \033[m", \
                    __func__, __FILE__, __LINE__);                            \
            fprintf(stderr, __VA_ARGS__);                                     \
            abort();                                                          \
        }                                                                     \
    } while (0)

#endif
