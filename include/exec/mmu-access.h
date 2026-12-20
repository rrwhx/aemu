#ifndef AEMU_EXEC_MMU_ACCESS_H
#define AEMU_EXEC_MMU_ACCESS_H

#include <stdint.h>

/* Resolved physical address and optional direct host mapping. */
typedef struct InterpDataAddress {
    uint8_t* host;
    uint64_t physical;
} InterpDataAddress;

typedef enum MMUAccessType {
    MMU_DATA_LOAD = 0,
    MMU_DATA_STORE = 1,
    MMU_INST_FETCH = 2,
} MMUAccessType;

/* x86 and AArch64 use these effective address-translation modes. */
enum { INTERP_MMU_USER = 1,
       INTERP_MMU_PAGING = 2,
       INTERP_MMU_PROTECTED = 4 };

enum { MMU_ACCESS_COUNT = MMU_INST_FETCH + 1 };

#endif
