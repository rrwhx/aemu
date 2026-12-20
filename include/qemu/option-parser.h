#ifndef AEMU_OPTION_PARSER_H
#define AEMU_OPTION_PARSER_H

#include <stdint.h>

struct DeviceOptions;

uint64_t emu_size_bytes(const char* size, const char* what);
void emu_device_option(struct DeviceOptions* opts, const char* arg);
_Noreturn void emu_option_error(const char* fmt, ...)
    __attribute__((format(printf, 1, 2)));

#endif
