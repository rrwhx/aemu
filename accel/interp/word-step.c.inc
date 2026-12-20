/* Shared by the decoders that consume one 16- or 32-bit instruction word.
 * Keep decode_word and the target checks in the interpreter translation unit
 * so that the cache hit path requires no indirect calls beyond replay. */
uint64_t interp_step(CPUState *cpu)
{
    uint64_t pc = interp_current_pc(cpu);
    if (unlikely(pc % TARGET_INSN_ALIGNMENT)) {
        misaligned_fetch(cpu, pc);
    }
    InterpWord word = interp_fetch_word(cpu, pc);
    DecodedInsn *slot = record_word(cpu, pc, word.bits);
    interp_plugin_word(pc, word.bits, word.length);

    InterpInsnContext ctx = prepare_word(cpu, word.bits, pc + word.length);
    if (unlikely(!decoded_insn_dispatch(slot, &ctx, word.bits, decode_word, &cpu->runtime.decode_stats))) {
        illegal_word(cpu, word.bits);
    }
    return finish_word(&ctx);
}
