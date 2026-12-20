#ifndef AEMU_BLOCK_H
#define AEMU_BLOCK_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/uio.h>

typedef enum BlockFormat {
    BLOCK_AUTO,
    BLOCK_RAW,
    BLOCK_QCOW2,
} BlockFormat;

typedef struct BlockOptions {
    const char* file;
    BlockFormat format;
    bool readonly, snapshot, backing;
    bool* write_failed; /* Optional sticky status owned by the machine. */
} BlockOptions;

typedef struct BlockBackend BlockBackend;

BlockBackend* block_open(const BlockOptions* opts);
/* Always releases the chain. Report the first write, flush or close error. */
bool block_close(BlockBackend* block);
uint64_t block_length(const BlockBackend* block);
bool block_flush(BlockBackend* block);
/* The caller owns the guest buffers. Reads add the number of bytes
 * transferred to read_len, preserving transport-specific status bytes. */
bool block_transfer(BlockBackend* block, const struct iovec* iov, unsigned count,
                    uint64_t offset, bool write, uint32_t* read_len);
bool block_zero(BlockBackend* block, uint64_t offset, uint64_t length);

#endif
