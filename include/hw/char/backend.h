#ifndef AEMU_CHAR_BACKEND_H
#define AEMU_CHAR_BACKEND_H

#include <stdint.h>

typedef struct CharBackend {
    void (*write_byte)(void* opaque, uint8_t byte);
    void* opaque;
} CharBackend;

static inline void char_write_byte(CharBackend backend, uint8_t byte) {
    if (backend.write_byte) {
        backend.write_byte(backend.opaque, byte);
    }
}

#endif
