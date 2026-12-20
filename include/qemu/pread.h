#ifndef AEMU_PREAD_H
#define AEMU_PREAD_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/* Read exactly size bytes at offset without changing the file position. */
bool pread_full(int fd, void* buffer, size_t size, off_t offset);

#endif
