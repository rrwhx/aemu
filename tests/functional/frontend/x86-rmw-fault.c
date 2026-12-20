/* Check cached instruction results and faults without a guest signal handler. */
#include "aemu/core.h"
#include "cpu.h"
#include "hw/core/machine.h"
#include <assert.h>
#include <signal.h>
#include <string.h>

struct AemuCore {
    MachineState machine;
};

static void check_store(const uint8_t* code, size_t size, unsigned count) {
    const uint64_t operand = 4096, entry = 128, flags = 0xad7;
    const uint8_t initial[] = {0x78, 0x56, 0x34, 0x12};
    AemuCore* core = aemu_core_create(8192);
    assert(core);
    PhysicalAddressSpace* space = &core->machine.address_space;
    CPUState* cpu = core->machine.cpu;
    assert(aemu_core_write_ram(core, entry, code, size));
    assert(aemu_core_write_ram(core, operand, initial, sizeof(initial)));
    assert(aemu_core_write_reg(core, R_BX, operand));
    assert(aemu_core_write_reg(core, R_AX, 1));
    assert(aemu_core_write_reg(core, R_CX, count));
    assert(aemu_core_write_reg(core, AEMU_CORE_PC, entry));
    assert(aemu_core_run(core, 1).stop == AEMU_CORE_BUDGET);

    /* Preserve the decoded instruction while protecting the data page. */
    space->regions[0].size = operand;
    space->regions[1] = (MemoryRegion){
        .base = operand,
        .offset = operand,
        .size = 4096,
        .kind = MEMORY_ROM,
    };
    space->region_count = 2;
    cpu_env(cpu)->flags = flags;
    assert(aemu_core_write_reg(core, AEMU_CORE_PC, entry));

    AemuCoreResult result = aemu_core_run(core, 1);
    AemuCoreException info;
    assert(result.stop == AEMU_CORE_FAULT && result.pc == entry && result.instructions == 0);
    assert(aemu_core_get_exception(core, &info));
    assert(info.address_space == AEMU_CORE_ADDRESS_VIRTUAL && info.address == operand);
    assert(cpu_env(cpu)->flags == flags);
    aemu_core_destroy(core);
}

/* Exercise the same cached instruction after changing the live vector state. */
static void check_simd(void) {
    const uint8_t code[] = {
        0xc5,
        0xfe,
        0x6f,
        0x03, /* vmovdqu (%ebx), %ymm0 */
        0xc5,
        0xfe,
        0x7f,
        0x43,
        0x40, /* vmovdqu %ymm0, 64(%ebx) */
        0xc5,
        0xfd,
        0x74,
        0xc0, /* vpcmpeqb %ymm0, %ymm0, %ymm0 */
        0xc5,
        0xfd,
        0xd7,
        0xc0, /* vpmovmskb %ymm0, %eax */
        0xc5,
        0xf8,
        0x77, /* vzeroupper */
        0x66,
        0x0f,
        0xef,
        0xc0, /* pxor %xmm0, %xmm0 */
    };
    const unsigned pc = 128;
    AemuCore* core = aemu_core_create_with_cpu(8192, "Haswell", NULL, 0);
    assert(core);
    CPUState* cpu = core->machine.cpu;
    assert(aemu_core_write_ram(core, pc, code, sizeof(code)));
    /* The source crosses a page and moves between the fill and the hit. */
    uint8_t input[33], output[32];
    for (unsigned i = 0; i < sizeof(input); i++) {
        input[i] = i + 1;
    }
    assert(aemu_core_write_ram(core, 4090, input, sizeof(input)));
    for (unsigned pass = 0; pass < 2; pass++) {
        unsigned addr = 4090 + pass;
        assert(aemu_core_write_reg(core, R_BX, addr));
        assert(aemu_core_write_reg(core, AEMU_CORE_PC, pc));
        assert(aemu_core_run(core, 5).stop == AEMU_CORE_BUDGET);
        assert(aemu_core_read_ram(core, addr + 64, output, sizeof(output)));
        assert(!memcmp(input + pass, output, sizeof(output)));
        assert(cpu_env(cpu)->gpr[R_AX] == UINT32_MAX);
        assert(cpu_env(cpu)->vec[0].q[0] == UINT64_MAX && cpu_env(cpu)->vec[0].q[1] == UINT64_MAX);
        assert(cpu_env(cpu)->vec[0].q[2] == 0 && cpu_env(cpu)->vec[0].q[3] == 0);
        assert(aemu_core_run(core, 1).stop == AEMU_CORE_BUDGET);
        assert(cpu_env(cpu)->vec[0].q[0] == 0 && cpu_env(cpu)->vec[0].q[1] == 0);
    }
    assert(cpu->runtime.decode_stats.hits == 6);
    cpu_env(cpu)->xcr0 &= ~X86_XSTATE_YMM;
    assert(aemu_core_write_reg(core, AEMU_CORE_PC, pc));
    AemuCoreResult fault = aemu_core_run(core, 1);
    AemuCoreException info;
    assert(fault.stop == AEMU_CORE_EXCEPTION && aemu_core_get_exception(core, &info));
    assert(info.code == SIGILL && fault.instructions == 0 && fault.pc == pc);
    aemu_core_destroy(core);
}

int main(void) {
    const uint8_t sub[] = {0x29, 0x03};          /* sub [ebx/rbx], eax */
    const uint8_t sub_fs[] = {0x64, 0x29, 0x03}; /* sub fs:[ebx/rbx], eax */
    const uint8_t and_imm[] = {0x83, 0x23, 0x01};
    const uint8_t inc[] = {0xfe, 0x03};
    const uint8_t dec[] = {0xff, 0x0b};
    const uint8_t neg[] = {0xf7, 0x1b};
    const uint8_t shl[] = {0xc1, 0x23, 0x02};
    const uint8_t shld[] = {0x0f, 0xa5, 0x03};
    const uint8_t btc[] = {0x0f, 0xbb, 0x03};

    check_store(sub, sizeof(sub), 0);
    check_store(sub_fs, sizeof(sub_fs), 0);
    check_store(and_imm, sizeof(and_imm), 0);
    check_store(inc, sizeof(inc), 0);
    check_store(dec, sizeof(dec), 0);
    check_store(neg, sizeof(neg), 0);
    check_store(shl, sizeof(shl), 0);
    check_store(shld, sizeof(shld), 0);
    check_store(shld, sizeof(shld), 3);
    check_store(btc, sizeof(btc), 0);
    check_simd();
    return 0;
}
