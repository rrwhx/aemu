#ifndef AEMU_BLOCK_DRIVER_H
#define AEMU_BLOCK_DRIVER_H

#include "block/block.h"

#define QCOW_MAGIC UINT32_C(0x514649fb)

typedef struct BlockDriver {
    /* A NULL write buffer is an explicit zero range. */
    bool (*transfer)(BlockBackend*, uint8_t* buf, uint64_t offset, size_t length, bool write);
    bool (*flush)(BlockBackend*);
    void (*close)(BlockBackend*);
} BlockDriver;

struct BlockBackend {
    const BlockDriver* driver;
    void* opaque;
    BlockBackend* backing;
    uint64_t length;
    int fd;
    bool readonly, probed, pending;
    int write_error;
    bool* write_failed;
    char* filename;
};

extern const BlockDriver raw_driver;
extern const BlockDriver qcow2_driver;

typedef struct BackingFile {
    char name[1024];
    BlockFormat format;
} BackingFile;

bool block_file_io(int fd, void* data, uint64_t offset, size_t length, bool write);
bool block_file_sync(int fd);
bool block_read_backing(BlockBackend* block, uint8_t* buf, uint64_t offset, size_t length);
bool qcow2_open(BlockBackend* block, BackingFile* backing);
bool qcow2_overlay(BlockBackend* block, uint64_t length);

#endif
