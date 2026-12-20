#include "qemu/osdep.h"
#include "migration/stream.h"

int checkpoint_u64(FILE* stream, bool save, uint64_t* value) {
    if (save) {
        uint64_t encoded = htole64(*value);
        return checkpoint_bytes(stream, true, &encoded, sizeof(encoded));
    }
    uint64_t encoded;
    if (fread(&encoded, sizeof(encoded), 1, stream) != 1) {
        return -EIO;
    }
    *value = le64toh(encoded);
    return 0;
}

int checkpoint_bytes(FILE* stream, bool save, void* data, size_t size) {
    if (save) {
        return fwrite(data, 1, size, stream) == size ? 0 : -EIO;
    }
    return fread(data, 1, size, stream) == size ? 0 : -EIO;
}

int checkpoint_string(FILE* stream, bool save, char* text, size_t capacity) {
    size_t length = save ? strlen(text) : 0;
    CKPT_FIELD(length);
    if (length >= capacity) {
        return -EINVAL;
    }
    int status = checkpoint_bytes(stream, save, text, length);
    if (!status && !save) {
        if (memchr(text, 0, length)) {
            return -EINVAL;
        }
        text[length] = 0;
    }
    return status;
}

int checkpoint_uart_rx(FILE* stream, bool save, Fifo8* fifo, unsigned capacity) {
    unsigned count = save ? fifo8_num_used(fifo) : 0;
    uint8_t data[UINT8_MAX];
    CKPT_FIELD(count);
    if (count > capacity || count > sizeof(data)) {
        return -EINVAL;
    }
    if (save) {
        fifo8_peek_buf(fifo, data, count);
    }
    int status = checkpoint_bytes(stream, save, data, count);
    if (!status && !save) {
        fifo8_reset(fifo);
        fifo8_push_all(fifo, data, count);
    }
    return status;
}
