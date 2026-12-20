#ifndef AEMU_B200_QMD_H
#define AEMU_B200_QMD_H

#include "qemu/bswap.h"

enum { QMD_INCREMENT = 0,
       QMD_SCHEDULE = 1,
       QMD_COPY = 3,
       QMD_DECREMENT = 4 };

typedef struct QmdLink {
    uint64_t addr;
    uint8_t action;
    bool enabled;
} QmdLink;

/* Submission reads only the scheduling fields. A ready grid reads
 * launch state and snapshots its constants at dispatch time. */
typedef struct QmdHeader {
    uint8_t version, type;
    uint16_t depends;
    bool held, wait, arrive;
    uint32_t wait_id, arrive_id;
    uint16_t reference;
    QmdLink link[2];
} QmdHeader;

bool b200_qmd_header(QmdHeader* header, const uint8_t* q, unsigned version);
struct B200;
bool b200_read_qmd(struct B200* s, uint64_t addr);

#endif
