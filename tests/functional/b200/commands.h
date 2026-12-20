/* AEMU command protocol shared by the bare-metal and Linux guests. */
#include "aemu/b200.h"

static uintptr_t control;
static void diagnose(void);

static void command(uint64_t base, unsigned mode, unsigned count, unsigned error) {
    write32(control, AEMU_B200_MODE, mode);
    write64(control, AEMU_ACCEL_BASE_LO, base);
    write32(control, AEMU_ACCEL_COUNT, count);
    write32(control, AEMU_ACCEL_CMD, AEMU_ACCEL_START);
    unsigned status = wait_status(control);
    if (status != (error ? AEMU_ACCEL_FAULT : AEMU_ACCEL_DONE) ||
        read32(control, AEMU_ACCEL_ERROR) != error) {
        diagnose();
        CHECK(false);
    }
    CHECK(read32(control, AEMU_ACCEL_IRQ_STATUS) == status);
    if (!error) {
        CHECK(read32(control, AEMU_ACCEL_COMPLETED) == count);
    }
    write32(control, AEMU_ACCEL_CMD, AEMU_ACCEL_ACK);
}
