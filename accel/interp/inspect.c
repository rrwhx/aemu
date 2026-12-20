#include "qemu/osdep.h"
#include "exec/target-registers.h"
#include "exec/stats.h"
#include "exec/interp-runtime.h"
#include "exec/target.h"
#ifndef CONFIG_USER_ONLY
#include "hw/core/machine.h"
#endif

void interp_dump_cpu(CPUState* cpu, FILE* out) {
    fprintf(out, "* CPU #0: %s model=%s pc=0x%" PRIx64, interp_target.name,
            cpu->model_name, interp_current_pc(cpu));
    interp_target_dump_id(cpu, out);
    fputc('\n', out);
#ifdef CONFIG_USER_ONLY
    InterpHWCaps caps = interp_cpu_features(cpu, out);
    fprintf(out, "AT_HWCAP=0x%" PRIx64 " AT_HWCAP2=0x%" PRIx64 "\n", caps.hwcap, caps.hwcap2);
#else
    interp_cpu_features(cpu, out);
#endif
}

#ifdef CONFIG_STAT
static void dump_privilege_stats(CPUState* cpu, FILE* out, unsigned privilege, const char* name) {
    static const char* const labels[COUNTER_MAX] = {
#define LABEL(event) [event] = #event ":",
        INSN_COUNTERS(LABEL)
#undef LABEL
    };
    for (unsigned i = 0; i < COUNTER_MAX; i++) {
        uint64_t value = cpu->runtime.insn_counters[privilege][i];
#ifdef CONFIG_USER_ONLY
        if (i == COUNTER_INST) {
            value = cpu->runtime.icount;
        }
#endif
        fprintf(out, "%s, %-31s %20" PRIu64 "\n", name, labels[i], value);
    }
}

static void dump_cache(FILE* out, const char* name, uint64_t hits, uint64_t misses) {
    uint64_t total = hits + misses;
    fprintf(out, "%s hits=%" PRIu64 " misses=%" PRIu64 " hit-rate=%.2f%%\n",
            name, hits, misses, total ? 100.0 * hits / total : 0);
}

void interp_dump_counters(CPUState* cpu, FILE* out) {
    const InterpCounters* c = &cpu->runtime.counters;
    const InsnCounters* counts = &cpu->runtime.insn_counters;
    dump_cache(out, "code-page", c->code_hits, c->code_misses);
#ifdef CONFIG_USER_ONLY
    dump_cache(out, "data-page", c->data_hits, c->data_misses);
#else
    const SoftTLB* tlb = &cpu->runtime.tlb;
    dump_cache(out, "soft-tlb", c->data_hits, c->data_misses);
    fprintf(out, "tlb flushes=%" PRIu64 " context=%" PRIu64 " explicit=%" PRIu64 " wraps=%" PRIu64 "\n", tlb->flushes, tlb->switches, tlb->flushes - tlb->switches,
            tlb->wraps);
    fprintf(out, "mmio reads=%" PRIu64 " writes=%" PRIu64 "\n", c->mmio_reads, c->mmio_writes);
#endif
    fprintf(out, "memory loads=%" PRIu64 " stores=%" PRIu64 "\n"
                 "cross-page fetches=%" PRIu64 " loads=%" PRIu64 " stores=%" PRIu64 "\n"
                 "interrupts=%" PRIu64 " exceptions=%" PRIu64 "\n",
            insn_count_total(*counts, COUNTER_INST_LOAD), insn_count_total(*counts, COUNTER_INST_STORE),
            c->split_fetches, insn_count_total(*counts, COUNTER_INST_CROSS_PAGE_LOAD),
            insn_count_total(*counts, COUNTER_INST_CROSS_PAGE_STORE), c->interrupts, c->exceptions);
    fprintf(out, "syscalls=%" PRIu64 "\n", c->syscalls);
    if (interp_target.dump_exceptions) {
        interp_target.dump_exceptions(cpu, out);
    }
#ifdef CONFIG_USER_ONLY
    dump_privilege_stats(cpu, out, 0, "user");
#else
    for (unsigned i = 0; i < ARRAY_SIZE(interp_target.privilege_names); i++) {
        const char* name = interp_target.privilege_names[i];
        if (name) {
            dump_privilege_stats(cpu, out, i, name);
        }
    }
#endif
}
#endif

void interp_dump_stats(CPUState* cpu, FILE* out, uint64_t instructions, uint64_t elapsed_ns) {
    const DecodeStats* stats = &cpu->runtime.decode_stats;
    uint64_t lookups = stats->hits + stats->fills + stats->fallback;
    fprintf(out, "instructions=%" PRIu64 " run=%.6f s rate=%.2f MIPS\n",
            instructions, elapsed_ns / 1e9, elapsed_ns ? instructions * 1e3 / elapsed_ns : 0);
    fprintf(out, "decode hits=%" PRIu64 " fills=%" PRIu64 " fallback=%" PRIu64 " hit-rate=%.2f%%\n", stats->hits, stats->fills, stats->fallback,
            lookups ? 100.0 * stats->hits / lookups : 0);
#ifdef CONFIG_STAT
    interp_dump_counters(cpu, out);
#endif
}

#ifndef CONFIG_USER_ONLY
static const char* space_name(IoSpace space) {
    return space == IO_MMIO ? "mmio" : "ioport";
}

typedef struct MapRange {
    uint64_t base, size;
    const char* kind;
    const DeviceState* device;
} MapRange;

static int compare_range(const void* a, const void* b) {
    const MapRange *x = a, *y = b;
    return (x->base > y->base) - (x->base < y->base);
}

void interp_dump_mtree(CPUState* cpu, FILE* out) {
    const MachineState* m = interp_cpu_machine(cpu);
    const PhysicalAddressSpace* as = &m->address_space;
    static const char* const kinds[] = {
        [MEMORY_RAM] = "ram",
        [MEMORY_RAM_RESERVED] = "ram (reserved)",
        [MEMORY_ROM] = "rom",
    };
    /* MMIO and physical memory share one address space. Sorting this
     * snapshot preserves the bus's registration order and device pointers. */
    MapRange ranges[ARRAY_SIZE(as->regions) + ARRAY_SIZE(m->io.maps[0].regions)];
    for (unsigned s = 0; s < IO_SPACE_COUNT; s++) {
        const IoAddressMap* map = &m->io.maps[s];
        unsigned count = 0;
        if (s == IO_MMIO) {
            fputs("address-space: memory\n", out);
            for (unsigned i = 0; i < as->region_count; i++) {
                const MemoryRegion* r = &as->regions[i];
                ranges[count++] = (MapRange){r->base, r->size, kinds[r->kind], NULL};
            }
        } else {
            fputs("address-space: I/O\n", out);
        }
        for (unsigned i = 0; i < map->count; i++) {
            const MemoryRegion* r = &map->regions[i];
            ranges[count++] = (MapRange){
                r->base,
                r->size,
                space_name(s),
                r->device,
            };
        }
        qsort(ranges, count, sizeof(ranges[0]), compare_range);
        for (unsigned i = 0; i < count; i++) {
            const MapRange* r = &ranges[i];
            fprintf(out, "  %016" PRIx64 "-%016" PRIx64 "  %s",
                    r->base, r->base + r->size - 1, r->kind);
            if (r->device) {
                fputc(' ', out);
                fputs(io_device_name(r->device), out);
            }
            fputc('\n', out);
        }
    }
}

void interp_dump_bus(CPUState* cpu, FILE* out, const char* name) {
    const IoBus* bus = &interp_cpu_machine(cpu)->io;
    bool found = false;
    for (unsigned i = 0; i < bus->device_count; i++) {
        const DeviceState* d = &bus->devices[i];
        if (d->ops->child_bus && !strcmp(d->ops->child_bus, name)) {
            d->ops->dump_children(d->opaque, out, false);
            found = true;
        }
    }
    if (!found) {
        fprintf(out, "No %s bus attached\n", name);
    }
}

void interp_dump_qtree(CPUState* cpu, FILE* out, bool brief) {
    const IoBus* bus = &interp_cpu_machine(cpu)->io;
    fputs("bus: main-system-bus\n", out);
    for (unsigned i = 0; i < bus->device_count; i++) {
        const DeviceState* d = &bus->devices[i];
        fputs("  dev: ", out);
        fputs(io_device_name(d), out);
        fputs(bus->console == d ? " [console]\n" : "\n", out);
        if (d->ops->dump_children) {
            d->ops->dump_children(d->opaque, out, brief);
        }
        if (brief) {
            continue;
        }
        if (d->irq_out && d->irq_out->handler) {
            fprintf(out, "    irq -> %s[%d]\n", d->irq_out->target, d->irq_out->n);
        }
        for (unsigned s = 0; s < IO_SPACE_COUNT; s++) {
            const IoAddressMap* map = &bus->maps[s];
            for (unsigned j = 0; j < map->count; j++) {
                const MemoryRegion* r = &map->regions[j];
                if (r->device == d) {
                    fprintf(out, "    %s base=0x%" PRIx64 " size=0x%" PRIx64 "\n",
                            space_name(s), r->base, r->size);
                }
            }
        }
    }
}

void interp_dump_irqs(CPUState* cpu, FILE* out) {
    const MachineState* m = interp_cpu_machine(cpu);
    for (unsigned i = 0; i < m->line_count; i++) {
        const IRQLine* line = &m->lines[i];
        fprintf(out, "%s -> %s[%d] level=%d assertions=%" PRIu64 "\n",
                line->source, line->sink.target, line->sink.n, line->level, line->assertions);
    }
    interp_target_dump_irq(cpu, out);
}

static void print_deadline(FILE* out, const char* name, uint64_t deadline) {
    fprintf(out, " %s=", name);
    if (deadline == UINT64_MAX) {
        fputs("none", out);
    } else {
        fprintf(out, "%" PRIu64, deadline);
    }
}

void interp_dump_timers(CPUState* cpu, FILE* out) {
    const MachineState* m = interp_cpu_machine(cpu);
    uint64_t now = machine_clock_read(m);
    fprintf(out, "clock=%s frequency=%u Hz now=%" PRIu64 " rtc_ns=%" PRIu64 "\n",
            machine_uses_icount(m) ? "icount" : "virtual", m->clock.frequency, now,
            machine_rtc_read_ns(m));
    if (m->icount.enabled) {
        fprintf(out, "icount shift=%u sleep=%s\n", m->icount.shift, m->icount.sleep ? "on" : "off");
    }
    for (const GuestTimer* timer = m->timers; timer; timer = timer->next) {
        fprintf(out, "  %s", timer->name);
        print_deadline(out, "deadline", guest_timer_expire(timer));
        uint64_t idle = timer->idle_deadline
                            ? timer->idle_deadline(timer->opaque, now)
                            : guest_timer_expire(timer);
        print_deadline(out, "idle", idle);
        fputc('\n', out);
    }
}
#endif
