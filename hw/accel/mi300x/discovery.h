#ifndef AEMU_MI300X_DISCOVERY_H
#define AEMU_MI300X_DISCOVERY_H

#include <stdint.h>

#define MI300X_ROM_SIZE 4096
#define MI300X_TMR_SIZE (4u << 20)
#define MI300X_DISCOVERY_OFFSET (64u << 10)

void mi300x_rom_init(uint8_t* rom);
void mi300x_discovery_init(uint8_t* vram, uint64_t size);
uint32_t mi300x_discovery_reg(uint32_t byte_offset);

#endif
