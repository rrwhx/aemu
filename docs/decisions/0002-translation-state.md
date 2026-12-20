# 2. Invalidate translations and restore cold

**Context.** A change in privilege can change the physical page or access rights for the same virtual address. A restored guest can also use different host memory mappings.

**Decision.** Cache the page translation and checked permissions in the
per-CPU software TLB. Invalidate it by advancing a generation when the
effective context changes. Invalidate the instruction page too. Restore
the guest's architectural MMU state and memory, then rebuild translations
on demand. Host pointers are process-local.

Keep one fast fetch slot for the last executable page. On a page
change, system mode can reuse a translation from the shared SoftTLB.
In Ubuntu boot tests, a second fetch cache improved the fetch hit rate
but gave no consistent speedup over the 2,048-entry SoftTLB alone.

**Consequences.** Invalidating the table also discards unrelated cached entries. RISC-V MPRV can change the effective privilege for data access while instruction fetch retains the current privilege. Test a data access followed by a fetch at the same virtual page.

[Software TLB](../../include/exec/soft-tlb.h) · [Checkpoint contract](../../README.md#checkpoints)
