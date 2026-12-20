/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef QEMU_CRC32_H
#define QEMU_CRC32_H

#include <stdint.h>

extern const uint32_t crc32_ieee[256];
extern const uint32_t crc32_castagnoli[256];

static inline uint32_t crc32_update_byte(uint32_t crc, uint8_t byte, const uint32_t table[256])
{
    return (crc >> 8) ^ table[(uint8_t)(crc ^ byte)];
}

/* Raw reflected CRC, low byte first. The caller owns initial and final XORs. */
static inline uint32_t crc32_update_le(uint32_t crc, uint64_t data, unsigned bytes,
                                      const uint32_t table[256])
{
    while (bytes--) {
        crc = crc32_update_byte(crc, data, table);
        data >>= 8;
    }
    return crc;
}

#endif
