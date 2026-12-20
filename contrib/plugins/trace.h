#ifndef AEMU_EXAMPLE_TRACE_H
#define AEMU_EXAMPLE_TRACE_H

#include "plugins/aemu-plugin.h"
#include <cstdio>

namespace {
struct Trace {
    const AemuPluginInfo* info;
    FILE* out;

    void bytes(const void* data, unsigned size) {
        for (unsigned i = 0; i < size; i++) {
            fprintf(out, "%02x", static_cast<const uint8_t*>(data)[i]);
        }
        fputc('\n', out);
    }

    static void begin(void* opaque, uint64_t pc) {
        Trace* t = static_cast<Trace*>(opaque);
        fprintf(t->out, "begin %" PRIx64 "\n", pc);
    }

    static void registers(void* opaque, uint64_t pc) {
        Trace* t = static_cast<Trace*>(opaque);
        begin(opaque, pc);
        for (unsigned i = 0; i < t->info->gpr_count; ++i) {
            char name[16];
            uint64_t value;
            if (t->info->read_reg(t->info->cpu, i, &value)) {
                fprintf(t->out, "%s=%016" PRIx64 "%c", t->info->reg_name(i, name),
                        value, (i & 3) == 3 ? '\n' : ' ');
            }
        }
    }

    static void end(void* opaque, const AemuPluginInsn* insn) {
        static const char* const results[] = {"retired", "trap", "exit", "syscall"};
        Trace* t = static_cast<Trace*>(opaque);
        fprintf(t->out, "end %" PRIx64 " %" PRIx64 " %s ", insn->pc, insn->next_pc,
                results[insn->result]);
        t->bytes(insn->bytes, insn->length);
    }

    static void memory(void* opaque, uint64_t address, const void* data, unsigned size, bool write) {
        Trace* t = static_cast<Trace*>(opaque);
        fprintf(t->out, "mem %c %" PRIx64 " ", write ? 'W' : 'R', address);
        t->bytes(data, size);
    }

    static void atomic(void* opaque, uint64_t address, unsigned size, AemuAtomicOp op, bool success) {
        static const char* const names[] = {"rmw", "cas", "lr", "sc"};
        Trace* t = static_cast<Trace*>(opaque);
        fprintf(t->out, "atomic %s %" PRIx64 " %u %s\n", names[op], address, size,
                success ? "success" : "failed");
    }

    static void syscall(void* opaque, uint64_t number, const uint64_t args[6]) {
        Trace* t = static_cast<Trace*>(opaque);
        fprintf(t->out, "syscall %" PRIu64, number);
        for (unsigned i = 0; i < 6; i++) {
            fprintf(t->out, " %" PRIx64, args[i]);
        }
        fputc('\n', t->out);
    }

    static void syscall_ret(void* opaque, uint64_t number, int64_t result) {
        Trace* t = static_cast<Trace*>(opaque);
        fprintf(t->out, "syscall_ret %" PRIu64 " %" PRId64 "\n", number, result);
    }

    static void gpr(void* opaque, unsigned reg, unsigned size, unsigned shift,
                    bool write, uint64_t value) {
        Trace* t = static_cast<Trace*>(opaque);
        char name[16];
        fprintf(t->out, "reg %c %s %u %u %" PRIx64 "\n", write ? 'W' : 'R',
                t->info->reg_name(reg, name), size, shift, value);
    }

    static void stop(void* opaque) {
        Trace* t = static_cast<Trace*>(opaque);
        if (t->out != stdout) {
            fclose(t->out);
        }
        delete t;
    }

    static int open(const AemuPluginInfo* info, const char* path, AemuPluginCallbacks* ops) {
        if (info->abi != AEMU_PLUGIN_ABI) {
            return -1;
        }
        FILE* out = *path ? fopen(path, "w") : stdout;
        if (!out) {
            perror(path);
            return -1;
        }
        ops->opaque = new Trace{info, out};
        ops->stop = stop;
        fprintf(out, "%s %s %u\n", info->architecture, info->user_mode ? "user" : "system",
                info->word_bits);
        return 0;
    }
};
} // namespace
#endif
