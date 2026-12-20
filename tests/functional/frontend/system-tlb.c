/* Exercise the real board page walker and software TLB with a small page table.
 * The exception sinks record faults without requiring a guest vector table. */
#include "qemu/osdep.h"
#include "exec/interp-memory.h"
#include "hw/core/machine.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

int qemu_loglevel;
FILE* logfile;
static ArchCPU processor;
static CPUState* const cpu = &processor.parent_obj;
static MachineState machine;
static uint64_t ram[0x10000 / sizeof(uint64_t)];
static const uint64_t va = 0x8123;
static unsigned fault;
#ifndef TARGET_AARCH64
static unsigned fault_code;
#endif
static uint64_t fault_addr;

static IoResult read_device_value(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    *value = *(unsigned*)opaque;
    return IO_OK;
}

static void release_device(void* opaque) {
    *(unsigned*)opaque = 0;
}

static const DeviceClass read_device_ops = {
    .checkpoint_policy = IO_CHECKPOINT_STATELESS,
    .access = {
        .read = read_device_value,
        .widths = IO_WIDTH_4,
    },
    .fini = release_device,
};

static unsigned destroyed_cpus;

static void release_cpu(CPUState* owner) {
    const MachineState* machine = owner->runtime.machine;
    assert(machine->cpu == owner && io_region_count(&machine->io) == 0 && machine->address_space.backing);
    ++destroyed_cpus;
    free(owner);
}

static void check_machine_ownership(void) {
    MachineState first = {0}, second = {0};
    IoResource region = {.base = 0x100, .size = 4};
    unsigned first_value = 1, second_value = 2;
    uint64_t value;

    assert(machine_reserve_memory(&first, 0x3000));
    assert(machine_map_ram_range(&first, 0x1000, 0, 0x1000, MEMORY_RAM));
    const uint8_t firmware[] = {0xa5, 0x5a};
    assert(machine_map_rom(&first, 0x3000, 0x1000, 0x1000, firmware, sizeof(firmware)));
    assert(first.ram_size == 0x1000 && !dma_map(&first.platform_dma, 0x3000, 2, DMA_READ));
    assert(!machine_ram_ptr(&first, 0x3000, 2));
    const uint8_t* rom = machine_memory_ptr(&first, 0x3000, 3, false);
    assert(rom && !memcmp(rom, firmware, sizeof(firmware)) && rom[2] == 0);
    assert(machine_map_ram(&second, 0, 0x3000));
    CPUState* first_cpu = calloc(1, sizeof(*first_cpu));
    CPUState* second_cpu = calloc(1, sizeof(*second_cpu));
    assert(first_cpu && second_cpu);
    first_cpu->runtime.machine = &first;
    second_cpu->runtime.machine = &second;
    machine_attach_cpu(&first, first_cpu, release_cpu);
    machine_attach_cpu(&second, second_cpu, release_cpu);
    /* CPU teardown removes only its own timer and preserves board order. */
    unsigned later_value = 3;
    GuestTimer first_timer = {0}, cpu_timer = {0}, later_timer = {0};
    assert(guest_timer_init(&first_timer, &first, "board", NULL, &first_value));
    assert(guest_timer_init(&cpu_timer, &first, "cpu", NULL, first_cpu));
    cpu_timer.owner = first_cpu;
    assert(guest_timer_init(&later_timer, &first, "later", NULL, &later_value));
    machine_release_cpu(&first);
    assert(!first.cpu && first.timer_count == 2);
    assert(first.timers == &first_timer && first_timer.next == &later_timer);
    assert(first.timers_tail == &later_timer && first_timer.opaque == &first_value &&
           later_timer.opaque == &later_value);
    assert(!cpu_timer.machine && !cpu_timer.owner);
    assert(!machine_ram_ptr(&first, 0xfff, 2));
    uint8_t* first_byte = machine_ram_ptr(&first, 0x1000, 1);
    uint8_t* second_byte = machine_ram_ptr(&second, 0x1000, 1);
    assert(first_byte && second_byte);
    assert(first_byte == (uint8_t*)first.address_space.backing);
    *first_byte = 1;
    assert(*second_byte == 0);

    assert(io_register_device(&first.io, IO_MMIO, region, &first_value, &read_device_ops));
    assert(io_register_device(&second.io, IO_MMIO, region, &second_value, &read_device_ops));
    assert(machine_validate_address_space(&first));
    assert(!machine_validate_address_space(&second));
    const DeviceRegistration overlapping[] = {
        {IO_MMIO, {0x104, 4}, &first_value, &read_device_ops},
        {IO_MMIO, {0x106, 4}, &second_value, &read_device_ops},
    };
    assert(!io_register_devices(&first.io, overlapping,
                                sizeof(overlapping) / sizeof(overlapping[0])));
    assert(io_read(&first.io, IO_MMIO, 0x104, 4, &value) == IO_UNMAPPED);
    assert(io_can_read(&first.io, IO_MMIO, region.base, 4));
    assert(!io_can_read(&first.io, IO_MMIO, region.base, 2));
    assert(!io_can_write(&first.io, IO_MMIO, region.base, 0, 4));
    assert(io_read(&first.io, IO_MMIO, region.base, 2, &value) == IO_ACCESS_ERROR);
    assert(io_read(&first.io, IO_MMIO, region.base, 4, &value) == IO_OK && value == 1);
    assert(io_read(&second.io, IO_MMIO, region.base, 4, &value) == IO_OK && value == 2);
    machine_destroy(&first);
    assert(destroyed_cpus == 1 && second.cpu == second_cpu);
    assert(!first_value && io_read(&first.io, IO_MMIO, region.base, 4, &value) == IO_UNMAPPED);
    assert(!machine_ram_ptr(&first, 0x1000, 1));
    assert(io_read(&second.io, IO_MMIO, region.base, 4, &value) == IO_OK && value == 2);
    IoResource window = {.base = 0x10000, .size = 0x10000};
    unsigned port = 0x12345678;
    assert(io_register_device(&second.io, IO_PORT, region, &port, &read_device_ops));
    assert(io_register_port_window(&second.io, window));
    assert(io_read(&second.io, IO_MMIO, window.base + region.base, 4, &value) == IO_OK);
    assert(value == port);
    assert(io_read(&second.io, IO_MMIO, window.base + 0x64, 1, &value) == IO_OK && value == 0xff);
    assert(io_write(&second.io, IO_MMIO, window.base + 0x60, 0, 1) == IO_OK);
    machine_destroy(&second);
    assert(destroyed_cpus == 2 && !second_value);
}

_Noreturn void cpu_fault(CPUState* c, const char* fmt, ...) {
    abort();
}

#ifdef TARGET_AARCH64
const MachineClass machine_class = {0};
static uint32_t fault_iss;

_Noreturn void aarch64_exception(CPUState* c, unsigned ec, uint32_t iss, uint64_t far) {
    fault = ec;
    fault_addr = far;
    fault_iss = iss;
    interp_abort_insn(&c->runtime);
}
#else
static uint64_t pc_unassigned(uint64_t addr, unsigned size, bool write) {
    assert(write && machine_memory_ptr(&machine, addr, size, false));
    return 0;
}

const MachineClass machine_class = {
    .mmio = {.allow_fetch = true, .unassigned = pc_unassigned},
};

_Noreturn void x86_fault(CPUState* c, unsigned vector, unsigned code) {
    fault = vector;
    fault_code = code;
    fault_addr = cpu_env(c)->cr[2];
    interp_abort_insn(&c->runtime);
}

uint64_t interp_mmio_fault(CPUState* c, uint64_t addr, uint64_t pa, unsigned size,
                           MMUAccessType access) {
    abort();
}
#endif

static void set_user(bool user) {
#ifdef TARGET_AARCH64
    cpu_env(cpu)->pstate = user ? 0 : 4;
#else
    cpu_env(cpu)->seg[S_CS].selector = user ? 3 : 0;
#endif
}

static void map_page(uint64_t pa, bool user, bool writable, bool executable) {
#ifdef TARGET_AARCH64
    cpu_env(cpu)->sctlr = 1;
    cpu_env(cpu)->tcr = 25; /* Three levels with a 4 KiB granule. */
    cpu_env(cpu)->ttbr0 = 0x1000;
    ram[0x1000 / 8] = 0x2003;
    ram[0x2000 / 8] = 0x3003;
    ram[0x3000 / 8 + 8] = pa | 0x403 | (user ? 64 : 0) | (writable ? 0 : 128) |
                          (executable ? 0 : (UINT64_C(3) << 53));
#else
    /* PAE exercises NX on both i386 and x86-64. */
    cpu_env(cpu)->cr[0] = (1ULL << 31) | (1U << 16) | 1;
    cpu_env(cpu)->cr[3] = 0x1000;
    cpu_env(cpu)->cr[4] = 1U << 5;
    cpu_env(cpu)->efer = 1U << 11;
#ifdef TARGET_X86_64
    cpu_env(cpu)->efer |= 1U << 10;
    ram[0x1000 / 8] = 0x4007;
    ram[0x4000 / 8] = 0x2007;
#else
    ram[0x1000 / 8] = 0x2001;
#endif
    ram[0x2000 / 8] = 0x3007;
    ram[0x3000 / 8 + 8] = pa | 1 | (user ? 4 : 0) | (writable ? 2 : 0) |
                          (executable ? 0 : (UINT64_C(1) << 63));
#endif
}

static void expect_fault(MMUAccessType access) {
    fault = 0;
    if (!sigsetjmp(cpu->runtime.trap, 0)) {
        if (access == MMU_INST_FETCH) {
            interp_fetch_page(cpu, va);
        } else {
            interp_translate(cpu, va, access);
        }
        abort();
    }
#ifdef TARGET_AARCH64
    assert(fault == (access == MMU_INST_FETCH ? 0x20u : 0x24u));
#else
    assert(fault == 14);
#endif
    assert(fault_addr == va);
}

static void check_privileged_pages(void) {
    set_user(false);
    map_page(0x5000, true, true, true);
    interp_tlb_flush(cpu);
    uint64_t pa;
    assert(interp_probe_read(cpu, va, &pa) && pa == 0x5123);
    assert(cpu_ld(cpu, va, 1) == *((uint8_t*)ram + pa));
#ifdef TARGET_AARCH64
    cpu_env(cpu)->pstate |= A64_PSTATE_PAN;
    assert(!interp_probe_read(cpu, va, &pa));
    cpu_env(cpu)->unpriv_access = true;
    assert(interp_translate(cpu, va, MMU_DATA_LOAD) == 0x5123);
    cpu_env(cpu)->unpriv_access = false;
    cpu_env(cpu)->pstate &= ~A64_PSTATE_PAN;

    /* Independently indexed TTBR0 and TTBR1, using a single level-3 table.
     * Both root tables are smaller than a guest page (TnSZ=39). */
    const uint64_t upper = UINT64_MAX << 25;
    for (unsigned shift = 14; shift <= 16; shift += 2) {
        unsigned tg0 = shift == 14 ? 2 : 1, tg1 = shift == 14 ? 1 : 3;
        cpu_env(cpu)->tcr = 39 | (tg0 << 14) | (39 << 16) | ((uint64_t)tg1 << 30);
        cpu_env(cpu)->ttbr0 = 0x4000;
        cpu_env(cpu)->ttbr1 = 0x8000;
        uint64_t entry = (va >> shift) & ((1U << (25 - shift)) - 1);
        uint64_t offset = va & ((1U << shift) - 1);
        ram[0x4000 / 8 + entry] = 0x403;
        ram[0x8000 / 8 + entry] = 0x10403;
        assert(interp_probe_read(cpu, va, &pa) && pa == offset);
        assert(interp_probe_read(cpu, upper | va, &pa) && pa == 0x10000 + offset);
        cpu_env(cpu)->ttbr1 |= UINT64_C(1) << 44;
        assert(!interp_probe_read(cpu, upper | va, &pa));
    }
#else
    cpu_env(cpu)->cr[4] |= X86_CR4_SMAP | X86_CR4_SMEP;
    assert(!interp_probe_read(cpu, va, &pa));
    cpu_env(cpu)->flags |= UINT64_C(1) << 18;
    assert(interp_translate(cpu, va, MMU_DATA_LOAD) == 0x5123);
    cpu_env(cpu)->supervisor_access = X86_SUPERVISOR_IMPLICIT;
    expect_fault(MMU_DATA_LOAD);
    assert(fault_code == 1);
    cpu_env(cpu)->supervisor_access = X86_SUPERVISOR_STACK;
    assert(interp_translate(cpu, va, MMU_DATA_LOAD) == 0x5123);
    cpu_env(cpu)->supervisor_access = X86_SUPERVISOR_DEFAULT;
    expect_fault(MMU_INST_FETCH);
    assert(fault_code == 17);
    cpu_env(cpu)->flags &= ~(UINT64_C(1) << 18);
    expect_fault(MMU_DATA_LOAD);
    assert(fault_code == 1);
    cpu_env(cpu)->cr[4] &= ~(X86_CR4_SMAP | X86_CR4_SMEP);
#ifdef TARGET_X86_64
    cpu_env(cpu)->cr[4] |= X86_CR4_LA57;
    cpu_env(cpu)->cr[3] = 0x9000;
    ram[0x9000 / 8 + 1] = 0x1007;
    uint64_t high = (UINT64_C(1) << 48) | va;
    assert(interp_probe_read(cpu, high, &pa) && pa == 0x5123);
    assert(!interp_probe_read(cpu, va, &pa));
#endif
#endif
}

static void check_fetch_translation_reuse(void) {
    uint64_t* pt = ram + 0x3000 / sizeof(*pt);
    unsigned index = va >> EXEC_PAGE_BITS;
    uint64_t next = va + EXEC_PAGE_SIZE;
    set_user(true);
    map_page(0x6000, true, true, true);
    pt[index + 1] = pt[index];
    map_page(0x5000, true, true, true);
    interp_tlb_flush(cpu);
    const uint8_t* first = interp_fetch_page(cpu, va);
    assert(first == (uint8_t*)ram + 0x5123);
    assert(interp_fetch_page(cpu, next) == (uint8_t*)ram + 0x6123);
    InterpCounters before = cpu->runtime.counters;
    assert(interp_fetch_page(cpu, va) == first);
    /* Changing pages misses the single fetch slot but reuses the SoftTLB. */
    assert(cpu->runtime.counters.code_misses == before.code_misses + 1);
    assert(cpu->runtime.counters.data_hits == before.data_hits + 1);

    /* A flush must also revoke execute on a page outside the fetch slot. */
    assert(interp_fetch_page(cpu, next) == (uint8_t*)ram + 0x6123);
    map_page(0x5000, true, true, false);
    interp_tlb_flush(cpu);
    expect_fault(MMU_INST_FETCH);
    pt[index + 1] = 0;
}

static void check_generation_wrap(void) {
    /* Leave a valid generation-zero translation in the slot that will be
     * looked up again immediately after the 32-bit counter wraps. */
    map_page(0x5000, true, true, true);
    set_user(false);
    soft_tlb_select(&cpu->runtime.tlb, interp_mmu_context(cpu, MMU_INST_FETCH));
    cpu->runtime.tlb.generation = 0;
    assert(interp_fetch_page(cpu, va) == (uint8_t*)ram + 0x5123);
    map_page(0x7000, true, true, true);
    uint64_t flushes = cpu->runtime.tlb.flushes, wraps = cpu->runtime.tlb.wraps;
    cpu->runtime.tlb.generation = UINT32_MAX;
    interp_tlb_flush(cpu);
    assert(cpu->runtime.tlb.generation == 0);
    assert(cpu->runtime.tlb.flushes == flushes + 1 && cpu->runtime.tlb.wraps == wraps + 1);
    assert(interp_fetch_page(cpu, va) == (uint8_t*)ram + 0x7123);
}

static void check_rom_access(void) {
    /* Warming reads and fetches must never grant a direct store pointer to ROM. */
    machine.address_space.regions[0].size = 0x6000;
    machine.address_space.regions[1] = (MemoryRegion){
        .base = 0x6000,
        .size = 0x1000,
        .offset = 0x6000,
        .kind = MEMORY_ROM,
    };
    machine.address_space.region_count = 2;
    map_page(0x6000, false, true, true);
    interp_tlb_flush(cpu);
    set_user(false);
    uint8_t* host = (uint8_t*)ram + 0x6123;
    *host = 0xa5;
    assert(cpu_ld(cpu, va, 1) == 0xa5 && interp_fetch_page(cpu, va) == host);
    if (!sigsetjmp(cpu->runtime.trap, 0)) {
        cpu_st(cpu, va, 1, 0x5a);
    }
    assert(*host == 0xa5);
    assert(interp_memory_page(cpu, va, 1, MMU_DATA_STORE).host == NULL);
    machine.address_space.region_count = 1;
    machine.address_space.regions[0].size = sizeof(ram);
    interp_tlb_flush(cpu);
}

#ifdef TARGET_AARCH64
static unsigned mmio_reads, mmio_writes;

static IoResult device_read(void* opaque, uint64_t offset, unsigned size, uint64_t* value) {
    ++mmio_reads;
    *value = 0x5a;
    return IO_OK;
}

static IoResult device_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    ++mmio_writes;
    return IO_OK;
}

static const DeviceClass byte_device_ops = {
    .checkpoint_policy = IO_CHECKPOINT_STATELESS,
    .access = {
        .read = device_read,
        .write = device_write,
        .widths = IO_WIDTH_1,
    },
};

static void expect_external_abort(uint64_t addr, unsigned size, MMUAccessType access) {
    fault = 0;
    if (!sigsetjmp(cpu->runtime.trap, 0)) {
        switch (access) {
        case MMU_DATA_LOAD:
            cpu_ld(cpu, addr, size);
            break;
        case MMU_DATA_STORE:
            cpu_st(cpu, addr, size, 1);
            break;
        case MMU_INST_FETCH:
            cpu_fetch(cpu, addr, size);
            break;
        }
        abort();
    }
    assert(fault == (access == MMU_INST_FETCH ? 0x20u : 0x24u));
    assert(fault_addr == addr);
    assert(fault_iss == (access == MMU_DATA_STORE ? 0x50u : 0x10u));
}

static void check_external_aborts(void) {
    const uint64_t pa = sizeof(ram);
    const uint64_t pc = va & ~UINT64_C(3);
    map_page(pa, true, true, true);
    interp_tlb_flush(cpu);

    expect_external_abort(va, 1, MMU_DATA_LOAD);
    expect_external_abort(va, 1, MMU_DATA_STORE);
    expect_external_abort(pc, 4, MMU_INST_FETCH);

    IoResource resource = {.base = pa + (pc & 4095), .size = 8};
    assert(io_register_device(&machine.io, IO_MMIO, resource, NULL, &byte_device_ops));
    assert(!interp_fetch_page(cpu, pc));
    assert(cpu_ld(cpu, va, 1) == 0x5a);
    cpu_st(cpu, va, 1, 1);
    expect_external_abort(va, 8, MMU_DATA_LOAD);
    expect_external_abort(va, 8, MMU_DATA_STORE);
    expect_external_abort(pc, 4, MMU_INST_FETCH);
    assert(mmio_reads == 1 && mmio_writes == 1);
    io_bus_destroy(&machine.io);
    expect_external_abort(va, 1, MMU_DATA_LOAD);
}
#endif

static void expect_split_store_fault(unsigned size) {
    if (!sigsetjmp(cpu->runtime.trap, 0)) {
        if (size == 4) {
            cpu_st(cpu, 0x8ffe, 4, 0x44332211);
        } else {
            static const uint8_t data[INTERP_MAX_ACCESS_SIZE];
            interp_store_bytes(cpu, 0x8ffe, data, size);
        }
        abort();
    }
}

static void check_faulting_split_store(void) {
    uint8_t* bytes = (uint8_t*)ram;
    uint64_t* pt = ram + 0x3000 / 8;
    map_page(0x7000, true, false, true);
    pt[9] = pt[8];
    map_page(0x5000, true, true, true);
    interp_tlb_flush(cpu);
    bytes[0x5ffe] = 0xaa;
    bytes[0x5fff] = 0xbb;
    bytes[0x7000] = 0xcc;
    bytes[0x7001] = 0xdd;

    const unsigned sizes[] = {4, 6, 10, 16, 32, 64};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        expect_split_store_fault(sizes[i]);
        assert(fault_addr == 0x9000);
#ifdef TARGET_AARCH64
        assert(fault == 0x24);
#else
        assert(fault == 14);
#endif
        assert(bytes[0x5ffe] == 0xaa && bytes[0x5fff] == 0xbb);
        assert(bytes[0x7000] == 0xcc && bytes[0x7001] == 0xdd);
    }

    /* A translated second page can still fall outside physical RAM. */
    map_page(sizeof(ram), true, true, true);
    pt[9] = pt[8];
    map_page(0x5000, true, true, true);
    interp_tlb_flush(cpu);
    machine.mode = MACHINE_MODE_CORE;
    expect_split_store_fault(32);
    assert(cpu->runtime.stop == INTERP_STOP_FAULT && cpu->runtime.stop_detail == sizeof(ram));
    assert(bytes[0x5ffe] == 0xaa && bytes[0x5fff] == 0xbb);
    machine.mode = MACHINE_MODE_SYSTEM;
#ifdef TARGET_AARCH64
    expect_split_store_fault(16);
    assert(fault == 0x24 && fault_addr == 0x9000 && fault_iss == 0x50);
    assert(bytes[0x5ffe] == 0xaa && bytes[0x5fff] == 0xbb);
#endif
}

typedef struct WriteProbe {
    unsigned count, width[2];
    uint64_t value[2];
} WriteProbe;

static IoResult probe_write(void* opaque, uint64_t offset, uint64_t value, unsigned size) {
    WriteProbe* probe = opaque;
    assert(probe->count < 2);
    assert(offset == (probe->count ? 8 : 0));
    probe->width[probe->count] = size;
    probe->value[probe->count++] = value;
    return IO_OK;
}

static const DeviceClass probe_write_ops = {
    .checkpoint_policy = IO_CHECKPOINT_STATELESS,
    .access = {
        .write = probe_write,
        .widths = IO_WIDTH_4 | IO_WIDTH_8,
    },
};

static void check_split_io(void) {
    WriteProbe probe = {0};
    IoResource resource = {.base = sizeof(ram), .size = 4096};
    assert(io_register_device(&machine.io, IO_MMIO, resource, &probe, &probe_write_ops));
    uint64_t* pt = ram + 0x3000 / 8;
    map_page(0x7000, true, false, true);
    pt[9] = pt[8];
    map_page(resource.base, true, true, true);
    interp_tlb_flush(cpu);
    expect_split_store_fault(16);
    assert(fault_addr == 0x9000 && probe.count == 0);

    pt[9] = pt[8];
    map_page(0x5000, true, true, true);
    interp_tlb_flush(cpu);
    uint8_t data[16];
    for (unsigned i = 0; i < sizeof(data); i++) {
        data[i] = i;
    }
    const InsnCounters* counts = &cpu->runtime.insn_counters;
    uint64_t stores = insn_count_total(*counts, COUNTER_INST_STORE);
    uint64_t splits = insn_count_total(*counts, COUNTER_INST_CROSS_PAGE_STORE);
    uint64_t writes = cpu->runtime.counters.mmio_writes;
    interp_store_bytes(cpu, 0x8ffc, data, sizeof(data));
    assert(insn_count_total(*counts, COUNTER_INST_STORE) == stores + 1);
    assert(insn_count_total(*counts, COUNTER_INST_CROSS_PAGE_STORE) == splits + 1);
    assert(cpu->runtime.counters.mmio_writes == writes + 2);
    assert(probe.count == 2 && probe.width[0] == 8 && probe.width[1] == 4);
    assert(probe.value[0] == UINT64_C(0x0b0a090807060504) && probe.value[1] == 0x0f0e0d0c);
    assert(!memcmp((uint8_t*)ram + 0x5ffc, data, 4));
#ifdef TARGET_AARCH64
    /* The device cannot accept the second, two-byte fragment. */
    expect_split_store_fault(4);
    assert(fault == 0x24 && fault_addr == 0x9000 && probe.count == 2);
    assert(!memcmp((uint8_t*)ram + 0x5ffc, data, 4));
#endif
    io_bus_destroy(&machine.io);
}

static void check_ram_boundaries(void) {
    uint8_t* bytes = (uint8_t*)ram;
    map_page(0x5000, true, true, true);
    ram[0x3000 / 8 + 9] = ram[0x3000 / 8 + 8] + 0x2000;
    interp_tlb_flush(cpu);
    cpu_st(cpu, 0x8ffe, 4, 0x44332211);
    assert(bytes[0x5ffe] == 0x11 && bytes[0x5fff] == 0x22);
    assert(bytes[0x7000] == 0x33 && bytes[0x7001] == 0x44);
    assert(cpu_ld(cpu, 0x8ffe, 4) == 0x44332211);
    assert(cpu_fetch(cpu, 0x8ffe, 4) == 0x44332211);

    uint8_t data[64], result[64];
    for (unsigned i = 0; i < sizeof(data); i++) {
        data[i] = i + 1;
    }
    interp_store_bytes(cpu, 0x8ffe, data, sizeof(data));
    assert(!memcmp(bytes + 0x5ffe, data, 2) && !memcmp(bytes + 0x7000, data + 2, 62));
    interp_load_bytes(cpu, 0x8ffe, result, sizeof(result), MMU_DATA_LOAD);
    assert(!memcmp(data, result, sizeof(data)));

    machine.address_space.regions[0].size = 0xf200;
    map_page(0xf000, true, true, true);
    interp_tlb_flush(cpu);
    cpu_st(cpu, va, 1, 0x42);
    assert(cpu_ld(cpu, va, 1) == 0x42);
    assert(!interp_memory_page(cpu, va, 1, MMU_DATA_STORE).host);
    assert(!interp_fetch_page(cpu, va));
    machine.address_space.regions[0].size = sizeof(ram);
    interp_tlb_flush(cpu);
}

int main(void) {
    check_machine_ownership();
    machine_init(&machine, MACHINE_MODE_SYSTEM);
    cpu->runtime.machine = &machine;
    machine.address_space.backing = (char*)ram;
    machine.address_space.regions[0] = (MemoryRegion){.size = sizeof(ram)};
    machine.address_space.region_count = 1;
    check_privileged_pages();
    check_fetch_translation_reuse();
    check_generation_wrap();
    check_rom_access();
    map_page(0x5000, true, false, false);
    set_user(true);
    assert(interp_translate(cpu, va, MMU_DATA_LOAD) == 0x5123);
    expect_fault(MMU_DATA_STORE);
    expect_fault(MMU_INST_FETCH);

    map_page(0x6000, false, true, true);
    interp_tlb_flush(cpu);
    set_user(false);
    const uint8_t* code = interp_fetch_page(cpu, va);
    assert(code == (uint8_t*)ram + 0x6123);
    assert(interp_translate(cpu, va, MMU_DATA_LOAD) == 0x6123);
#ifndef TARGET_AARCH64
    assert((ram[0x3000 / 8 + 8] & 0x60) == 0x20); /* Accessed, still clean. */
#endif
    cpu_st(cpu, va + 1, 1, 0x42);
    uint64_t hits = cpu->runtime.counters.code_hits;
    assert(interp_fetch_page(cpu, va + 1) == code + 1 && code[1] == 0x42);
    assert(cpu->runtime.counters.code_hits == hits + 1);
    assert(cpu->runtime.tlb.switches && cpu->runtime.tlb.flushes > cpu->runtime.tlb.switches);
#ifndef TARGET_AARCH64
    assert(ram[0x3000 / 8 + 8] & 0x40); /* First store marks the PTE dirty. */
#endif
    set_user(true);
    expect_fault(MMU_DATA_LOAD);
    expect_fault(MMU_DATA_STORE);
    expect_fault(MMU_INST_FETCH);
    map_page(0x7000, true, true, true);
    interp_tlb_flush(cpu);
    assert(interp_fetch_page(cpu, va) == (uint8_t*)ram + 0x7123);
#ifdef TARGET_AARCH64
    check_external_aborts();
#endif
    check_faulting_split_store();
    check_split_io();
    check_ram_boundaries();
    return 0;
}
