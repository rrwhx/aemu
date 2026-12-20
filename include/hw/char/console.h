#ifndef AEMU_CONSOLE_H
#define AEMU_CONSOLE_H

#include "exec/exec-events.h"
#include "hw/char/backend.h"
#include "hw/core/ioport.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void console_input_init(bool raw_terminal);
extern const CharBackend console_stdio;
size_t console_read(uint8_t* buffer, size_t capacity);
void console_poll_uart(const IoBus* bus);
bool console_uart_can_receive(const IoBus* bus);
void console_enable_monitor(void);
bool console_monitor_requested(void);
enum {
    CONSOLE_MONITOR_EOF = -1,
    CONSOLE_MONITOR_SWITCH = -2,
    CONSOLE_MONITOR_QUIT = -3,
    CONSOLE_MONITOR_HELP = -4,
};
int console_monitor_take_request(void);
int console_monitor_read(void);
void console_monitor_help(void);

int console_poll_fd(bool can_receive);
bool console_buffered(bool can_receive);

#endif
