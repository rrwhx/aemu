#ifndef AEMU_EXEC_DIFFTEST_H
#define AEMU_EXEC_DIFFTEST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum DiffProgType {
    DIFF_PROG_TYPE_ELF = 0,
    DIFF_PROG_TYPE_CKPT = 1,
} DiffProgType;

typedef struct DiffConfig {
    uint64_t ram_size; /* GiB, or zero to use the checkpoint's RAM size. */
    DiffProgType prog_type;
    char* elf_path;
    char* ckpt_dir;
    char* cpu_option;
    uint8_t has_debugcon;
    uint64_t debugcon_base_addr;
} DiffConfig;

typedef enum DiffMode {
    DIFF_MODE_CPU,
    DIFF_MODE_COSIM,
} DiffMode;

void difftest_init_mode(size_t ram_size_bytes, DiffMode mode);
void difftest_config_init_mode(DiffConfig* config, DiffMode mode);
/* Retain the previous reference machine if initialization fails. */
bool difftest_try_config_init_mode(const DiffConfig* config, DiffMode mode);
void difftest_exec(uint64_t n);
void difftest_destroy(void);

#endif
