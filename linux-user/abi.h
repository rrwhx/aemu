#ifndef AEMU_LINUX_USER_ABI_H
#define AEMU_LINUX_USER_ABI_H

#include <endian.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef TARGET_I386
typedef uint32_t GuestWord;
#define guest_word_le htole32
#else
typedef uint64_t GuestWord;
#define guest_word_le htole64
#endif

static inline int64_t host_result(int64_t result) {
    return result == -1 ? -errno : result;
}

unsigned linux_user_open_flags(unsigned flags, bool to_host);

#endif
