#define _GNU_SOURCE
#include "hw/char/console.h"
#include "qemu/fifo8.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static int input_flags = -1;
static volatile sig_atomic_t terminal_changed;
static struct termios saved_terminal;
static bool input_open;

static void console_signal(int sig);

static void console_write_byte(void* opaque, uint8_t byte) {
    ssize_t count;
    do {
        count = write(STDOUT_FILENO, &byte, 1);
    } while (count < 0 && errno == EINTR);
    if (count < 0) {
        /* Only a broken serial output pipe should end the console session. */
        if (errno == EPIPE) {
            console_signal(SIGPIPE);
        }
        perror("serial output");
    }
}

const CharBackend console_stdio = {.write_byte = console_write_byte};

/* Firmware can leave its UART FIFO full. Keep terminal input independent of
 * UART capacity so a monitor escape sequence can still stop the CPU. */
static struct {
    bool enabled, escaped, overrun;
    int request;
    uint8_t input[256];
    size_t next, end;
    Fifo8 serial;
} mux;

static void console_restore(void) {
    if (terminal_changed) {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_terminal);
    }
    if (input_flags >= 0) {
        fcntl(STDIN_FILENO, F_SETFL, input_flags);
    }
}

static void console_signal(int sig) {
    console_restore();
    signal(sig, SIG_DFL);
    raise(sig);
}

void console_input_init(bool raw_terminal) {
    int flags = fcntl(STDIN_FILENO, F_GETFL);
    if (flags < 0 || fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK) < 0) {
        return;
    }
    input_flags = flags;
    input_open = true;
    atexit(console_restore);

    /* Keep any handlers installed by the monitor or enclosing process. */
    static const int signals[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM};
    struct sigaction action = {.sa_handler = console_signal};
    sigemptyset(&action.sa_mask);
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); i++) {
        struct sigaction previous;
        if (sigaction(signals[i], NULL, &previous) == 0 &&
            previous.sa_handler == SIG_DFL) {
            sigaction(signals[i], &action, NULL);
        }
    }

    if (raw_terminal && tcgetattr(STDIN_FILENO, &saved_terminal) == 0) {
        struct termios terminal = saved_terminal;
        terminal.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP |
                              INLCR | IGNCR | ICRNL | IXON | IXOFF);
        terminal.c_lflag &= ~(ECHO | ECHONL | ICANON | IEXTEN | ISIG);
        terminal.c_cflag &= ~(CSIZE | PARENB);
        terminal.c_cflag |= CS8;
        terminal.c_cc[VMIN] = 1;
        terminal.c_cc[VTIME] = 0;
        terminal_changed = tcsetattr(STDIN_FILENO, TCSANOW, &terminal) == 0;
    }
}

static size_t console_read_input(uint8_t* buffer, size_t capacity) {
    if (!input_open || !capacity) {
        return 0;
    }

    ssize_t count = read(STDIN_FILENO, buffer, capacity);
    if (count > 0) {
        return count;
    }
    if (count == 0) {
        input_open = false;
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        perror("serial input");
        input_open = false;
    }
    return 0;
}

static void console_destroy_monitor(void) {
    fifo8_destroy(&mux.serial);
}

void console_enable_monitor(void) {
    if (!mux.enabled) {
        fifo8_create(&mux.serial, 4096);
        atexit(console_destroy_monitor);
        mux.enabled = true;
    }
}

bool console_monitor_requested(void) {
    return mux.request != 0;
}

int console_monitor_take_request(void) {
    int request = mux.request;
    mux.request = 0;
    return request;
}

void console_monitor_help(void) {
    fputs("\nCtrl+A c  switch between the serial console and monitor\n"
          "Ctrl+A h  show these shortcuts\n"
          "Ctrl+A x  exit AEMU\n"
          "Ctrl+A Ctrl+A  send a literal Ctrl+A to the guest serial console\n",
          stderr);
}

enum { MUX_AGAIN = -5,
       MUX_CONSUMED = -6,
       MUX_ESCAPE = 0x01 };

static int console_mux_key(void) {
    if (mux.next == mux.end) {
        mux.next = 0;
        mux.end = console_read_input(mux.input, sizeof(mux.input));
        if (!mux.end) {
            return input_open ? MUX_AGAIN : CONSOLE_MONITOR_EOF;
        }
    }
    uint8_t key = mux.input[mux.next++];
    if (!mux.escaped) {
        if (key != MUX_ESCAPE) {
            return key;
        }
        mux.escaped = true;
        return MUX_CONSUMED;
    }
    mux.escaped = false;
    switch (key) {
    case MUX_ESCAPE:
        return key;
    case 'c':
        return CONSOLE_MONITOR_SWITCH;
    case 'x':
        return CONSOLE_MONITOR_QUIT;
    case '?':
    case 'h':
        return CONSOLE_MONITOR_HELP;
    default:
        return MUX_CONSUMED;
    }
}

size_t console_read(uint8_t* buffer, size_t capacity) {
    if (!mux.enabled) {
        return console_read_input(buffer, capacity);
    }
    for (size_t i = 0; !mux.request && i < sizeof(mux.input); i++) {
        int key = console_mux_key();
        if (key >= 0) {
            if (!fifo8_is_full(&mux.serial)) {
                fifo8_push(&mux.serial, key);
            } else if (!mux.overrun) {
                fputs("aemu: serial input buffer overrun\n", stderr);
                mux.overrun = true;
            }
            continue;
        }
        if (key == CONSOLE_MONITOR_SWITCH || key == CONSOLE_MONITOR_QUIT) {
            mux.request = key;
            break;
        }
        if (key == CONSOLE_MONITOR_HELP) {
            console_monitor_help();
        } else if (key != MUX_CONSUMED) {
            break;
        }
    }
    uint32_t queued = fifo8_num_used(&mux.serial);
    uint32_t count = capacity < queued ? capacity : queued;
    if (count) {
        fifo8_pop_buf(&mux.serial, buffer, count);
        mux.overrun = false;
    }
    return count;
}

void console_poll_uart(const IoBus* bus) {
    const DeviceState* uart = bus->console;
    uint8_t bytes[64];
    size_t capacity = uart ? uart->ops->console_rx_capacity(uart->opaque) : 0;
    size_t count = console_read(bytes, capacity < sizeof(bytes) ? capacity : sizeof(bytes));
    if (uart && count) {
        uart->ops->console_rx(uart->opaque, bytes, count);
    }
}

bool console_uart_can_receive(const IoBus* bus) {
    const DeviceState* uart = bus->console;
    return uart && uart->ops->console_rx_capacity(uart->opaque) != 0;
}

int console_poll_fd(bool can_receive) {
    return input_open && (can_receive || mux.enabled) ? STDIN_FILENO : -1;
}

bool console_buffered(bool can_receive) {
    return mux.enabled && (mux.next != mux.end ||
                           (can_receive && !fifo8_is_empty(&mux.serial)));
}

int console_monitor_read(void) {
    for (;;) {
        int key = console_mux_key();
        if (key == MUX_AGAIN) {
            if (io_bus_poll(NULL, console_poll_fd(true), UINT64_MAX) < 0 && errno != EINTR) {
                perror("monitor wait");
                return CONSOLE_MONITOR_EOF;
            }
        } else if (key != MUX_CONSUMED) {
            return key;
        }
    }
}
