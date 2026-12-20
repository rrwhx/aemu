# 6. Share kernel execution and preserve fault boundaries

## Context

A kernel can reach the SM100 interpreter from a host CUDA program, a
guest using the AEMU command registers or an NVIDIA driver using GB100
channels. The three callers supply different addresses and launch
metadata. A failure can occur before any work starts, during an
instruction, or while completing a dependency.

## Decision

Keep each wire format at its entry point. Give each operation below
one owner, so another entry point can reuse the same behavior.

| Operation | Owner and invariant |
| --- | --- |
| Load a linked kernel | The [CUBIN reader](../../hw/accel/b200/cubin.c) accounts for file-backed sections even if the section table comes first. Each module owns its globals and relocations. |
| Bind host registrations | The [Driver](../../cuda/driver.c) owns the current context. The [Runtime](../../cuda/runtime.c) retains process registrations and invalidates cached handles when the context identity changes. An allocator can reuse a pointer. |
| Select a grid | The [QMD reader](../../hw/accel/b200/qmd.c) and CUBIN path produce the same grid shape. Apply static block constraints before graph capture. Select cluster geometry before computing residency, advancing queues or cancelling work. |
| Execute an instruction | The [warp interpreter](../../hw/accel/b200/sass.c) advances the issuing group together. Only lanes selected by the instruction's predicates participate in memory effects and waits. Cache register indices and the execution operation. Read current register values at issue. |
| Transfer tensor data | The [tensor map](../../hw/accel/b200/tensor-map.h) defines elements, payload bytes and shared storage per unit. A completion barrier counts payload bytes. For 128 padded U6 elements the transfer carries 96 bytes into 128 bytes of shared storage. |
| Finish a grid | The [scheduler](../../hw/accel/b200/scheduler.c) handles both synchronous empty grids and grids that execute instructions. A failed queue writeback cannot release a successor. Preserve the first error reported by a nested operation. |

## Recovery and validation

The [GPU MMU](../../hw/accel/b200/mmu.c) determines the fault while
checking the requester and access type. A privileged copy can still
fail a read-only check. A probe used for debugging or capture must
leave fault and access counters unchanged.

An SM instruction validates its participating lanes before committing
writes. A copy engine can commit a prefix and resume at its saved cursor.
Test these cases separately. Replaying a completed prefix can duplicate
an atomic operation or overwrite data changed by the guest. Preserve
the channel and its compute state through a replayable fault. Resolve
addresses again after the guest changes a mapping.

Treat the scheduling slice and the grid watchdog separately. Exhausting
one slice yields to the event loop. The watchdog scales with grid geometry
so a large grid can run across many slices. On the host, retain the first
failed launch through zero-byte copies until synchronization. For device
atomics, validate every participating lane before the first write and
preserve lane order when addresses alias. The [CUDA atomic check](../../tests/functional/cuda/atomics.py)
compares the numeric rows because CUDA 13's sample can print success
even when a deterministic result is wrong.

Keep guest driver revisions in the GSP protocol and RM layout code.
For example, an R620 control can span two records. Parse the declared
parameter length from the first header and require the complete payload
only after assembly. Keep the queues and SM execution shared with the
earlier driver paths.

Use [engine tests](../../tests/functional/b200/engine.c) for instruction
semantics and [PCI tests](../../tests/functional/pci/gb100.c) for command
ordering and replay. A [single-grid recording](../../cuda/README.md#capture-and-replay-one-grid)
contains a dispatch and its memory regions. It omits the driver,
queue state and completion interrupts. For application validation,
check the guest result, issued operations and an independent numerical
reference. A decoded instruction need never execute.
