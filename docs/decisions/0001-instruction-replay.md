# 1. Cache a single instruction

**Context.** The monitor, plugins, differential tests and instruction-driven
clock all need a precise instruction boundary. A cached fetch can encounter
new code, different permissions or different live register values.

**Decision.** Reuse decoded operands and the selected execution function
for one instruction. Validate against the current instruction bytes and
preserve the target's execution checks. The target returns a successor PC.
The shared loop handles retirement and tool notifications.

All five targets use 262,144 direct-mapped slots per CPU. The slot size
depends on the target operands. A concrete CPU can exceed a thread's
stack limit. Use the CPU lifecycle helpers or static storage for a test
fixture and let untouched pages stay unallocated.

A plugin can observe the fetched word on the fixed-word and parcel paths.
Reading the PC as data can fail on an execute-only page. The x86 decoder
fetches bytes incrementally and has no equivalent complete-word event.

**Consequences.** A cache hit still pays for fetch and dispatch. Tests can
compare the cold and replay paths using the same PC, changed code and
cross-page faults. A future change in execution granularity would need to
preserve these observation points.

[Decode cache](../../include/exec/decode-cache.h) · [Run loop](../../accel/interp/exec-loop.c)
