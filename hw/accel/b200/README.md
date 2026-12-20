# Blackwell B200 compute model

AEMU executes a subset of the 128-bit SM100a SASS instruction set in C.
A guest can submit a kernel by address or load a linked CUDA binary
(CUBIN) by entry name. All five system targets use the same interpreter.
The simulator has no GPU, CUDA library or C++ runtime dependency.

For host programs, use [aemu-cuda or the host libraries](../../../cuda/README.md).
Use `b200-pci` for direct programming through the AEMU test ID `1234:b200`.
Use `gb100-pci` to run the [NVIDIA driver experiments](../../../tests/functional/b200/nvidia/README.md).
Both paths feed the same grid scheduler, warp interpreter and Tensor Core
model. Graphics, NVLink, complete CUDA compatibility and cycle timing are
outside the current scope.

## NVIDIA driver interface

`-device gb100-pci` exposes PCI ID `10de:2901`, subsystem `10de:1999`,
and 512 MiB of demand-paged framebuffer memory by default. Set the size
per board with `-device gb100-pci,vram=2G`. Values from `512M` to `256G` are
accepted, with MiB assumed for bare numbers. BAR1 starts at 256 MiB.
The guest can [resize BAR1](../../pci/README.md#resizable-bars) to any
power of two from 256 MiB through the framebuffer size. The GPU page
tables still translate accesses through the aperture.

The guest driver programs BARs, submits commands, receives interrupts
and loads firmware data through guest DMA. The framebuffer uses a sparse
anonymous mapping.
Large configurations need enough host virtual address space and enough
physical memory for the pages the guest actually writes.

* [gb100.c](gb100.c) owns PCI registers, Falcon external memory, FSP
  packets and device lifecycle. [irq.c](irq.c) groups interrupt sources
  into subtrees and routes them to PCI messages or INTx.
* [mmu.c](mmu.c) walks the GPU page tables and maps BAR windows.
  [fault.c](fault.c) manages replayable faults and access notifications.
* [channel.c](channel.c) reads pushbuffers through the shared
  [packet decoder](fifo.h). [mme.c](mme.c) handles programmable macros.
  [queue.c](queue.c) resolves PCAS signals and dependencies. The
  [QMD decoder](qmd.c) reads scheduling fields at submission and snapshots
  launch data at dispatch. GB100 and the host CUDA adapter use a shared
  [grid budget and stepping path](engine.c). It allows at least 2^28
  steps, or 32,768 steps per launched warp for larger grids, capped at the
  largest 32-bit step count. The limit includes all CTAs in every cluster.
  Short scheduler slices still let other channels and device work run.
  AEMU test devices keep their explicit step limit. Replay uses the
  recorded limit.
* [scheduler.c](scheduler.c) runs bounded compute and command quanta.
  [copy.c](copy.c) handles C9B5 methods, copies and scrubbing.
  [semaphore.c](semaphore.c) handles waits and releases across engines.
  Both engines can suspend work while UVM services a fault.
* [gsp.c](gsp.c) walks the firmware image page tree, locates the LibOS
  RMARGS descriptor and consumes the command and status rings. It models
  GSP behavior at the RPC boundary. The RISC-V firmware and boot chain
  are not executed. The optional log includes a CRC of the image bytes
  visible to the device.
* [rm.c](rm.c) routes resource manager (RM) controls for R580, R595 and
  R620. [rm-objects.c](rm-objects.c) scopes handles by RM client. Duplicate
  handles retain a reference to the same address space. Only GPFIFO
  objects allocate channel state. [rm-events.c](rm-events.c) registers
  system memory and delivers R620 operational events. Unknown RPCs
  return an error.

Resource limits and reported clocks describe a small functional model.
The tested layout has one GPC, four TPCs with two logical SMs each and
two logical copy engines. The scheduler, RM discovery tables and host
CUDA adapter share [this topology](caps.h). A portable eight-block cluster
fits within one GPC. The SM count describes the model's capacity and
does not imply parallel execution on the host.
The driver derives `%nsmid` from the total TPC count and SMs per TPC.
Both launch paths use eight virtual SM IDs. Resident CTAs on one SM
have disjoint warp IDs in the range 0 through 63.

The shader local and shared memory windows belong to the GPU address
space. Compute submissions snapshot both halves of each base address
at dispatch. This lets one channel initialize a window used by another
channel sharing the same address space. Generic local pointers refer
to a per-thread 24-bit offset within that window.

The guest UVM driver can install and revoke a GPU page directory through a
duplicate address-space handle. Existing channels observe the change.
The copy engine can write page tables in physical framebuffer memory
before the GPU can use their translations. The [vmGraph test](../../../tests/functional/b200/nvidia/vmGraph.cu)
maps one device allocation at both ends of a 32 GiB VA reservation.

The [host atomics check](../../../tests/functional/b200/nvidia/hostAtomics.cu)
uses mapped host memory. The RM control for GPU capability describes the
requester. The system memory query also checks PCIe Requester Enable.
Eligible integer operations on coherent system pages use the
[PCIe AtomicOps path](../../pci/README.md#pcie-atomicops). CUDA 13.5
reports partial host atomic support. Floating-point atomics use the
shader model.

### Managed memory

For managed memory, the guest driver handles allocation and migration.
A warp translates all participating lanes before committing a load,
store or atomic instruction. A faulting operation can post a C369 entry
to the replayable fault ring and signal interrupt vector 64. The channel
waits while the guest UVM driver services the fault. A replay restarts
the same group at the original PC. A cancellation reports the fault to
the affected channel. The [driver test](../../../tests/functional/b200/nvidia/vmGraph.cu)
checks a half-warp of resident atomic updates alongside a half-warp that
needs migration. A bulk tensor transfer keeps a separate cursor and
resumes at the faulting element. Shader fetch and external constant
bank reads can also request replay. The [PCI test](../../../tests/functional/pci/gb100.c)
faults first on a missing executable page and then on a write-protected
data page in the same launch.

Descriptor submission and final semaphore release require valid mappings.
A missing or protected command page stops the issuing channel with Xid 31.
The notifier keeps the first fault, including when a command targets a
queue on another channel. A failed queue update leaves that consumer's
cursors intact. Earlier releases remain visible and later releases and
dependent work are skipped. A global SM replay cannot repeat these
updates. AEMU does not implement the RM non-replayable fault recovery path.

A full C369 ring leaves the fault on its channel until the guest advances
GET. Each new record uses the GPU timer in nanoseconds at publication.
A virtual copy resumes at the first incomplete fragment. The tests
park five compute channels while a sixth completes, then drain the ring,
repair the mappings and replay. They also change a copied source word
before replay to verify that a completed prefix is never copied again.

The C365 buffers sample successful SM translations to system memory
when PCIe counting is enabled and the PTE permits it. Translation cache
hits do not generate new samples. A bounded table tracks the instance,
region, count and subregion mask. A threshold crossing selects one
enabled buffer and records the triggering 64 KiB address within the region.
The device sets VALID last and signals vector 65. Targeted or global
clears rearm the counters. Updating GET can signal unread records again.

The guest Unified Virtual Memory (UVM) driver controls migration. The
[managed memory tests](../../../tests/functional/b200/nvidia/driver-checks.md)
cover eviction under pressure and distinguish notification delivery on
4 KiB Linux from migration on 64 KiB Linux.

### Peer access and launch dependencies

Two endpoints on the same PCI root can exchange data using a staged
copy or direct peer access. The GSP programs a peer ID, remote domain
and mailbox. The GPU resolves peer PTEs against the current BAR mappings
before accessing the other device's framebuffer. Peer operations require
identity DMA. The [two-device test](../../../tests/functional/b200/nvidia/peer.cu)
checks kernel loads and stores and a peer copy with access enabled.

The guest driver builds the CUDA Graph. The device processes its native
PCAS commands and dependent QMDs. A channel allocates pending nodes
on demand and reuses slots after completion or invalidation. An address
index finds existing nodes. A FIFO holds runnable nodes in the order
they became ready. Both use slot numbers that remain valid across table
growth. Each node has up to two outgoing edges. The model limits
the table and the number of launches per submission to 65,536. The scheduler supports held nodes,
schedule, copy-and-schedule and dependency decrements. A join can issue
after the last incoming decrement. A zero-work QMD 4.1 chain head can
release a semaphore and schedule a successor without issuing a warp.
Completion can publish up to three semaphores, including 32-bit integer
reductions.

With R580 and R620, an uploaded [device graph](../../../tests/functional/b200/nvidia/deviceGraph.cu)
can launch another graph on its channel. The guest runtime issues a
64-bit atomic reduction to a special page in the GPU address space.
That page signals the same PCAS scheduler used by host submissions.
Every participating lane completes translation before any signal is
sent, so a replayable fault cannot duplicate a launch. The test covers
tail launch and fire-and-forget. The [conditional graph test](../../../tests/functional/b200/nvidia/conditional.cu)
also changes a kernel argument between replays. The guest runtime
selects branches and iterates a loop through device PCAS signals.

The [CDP2 test](../../../tests/functional/b200/nvidia/dynamic.cu) also
uses the PCAS scheduler. A parent kernel submits a child QMD. A completion
edge increments the pending count of an initially drained QMD 4.1 queue.
The scheduler dispatches one service CTA at a time, up to the descriptor's
batch limit. The guest runtime owns the queue payload. The service CTA
reads the batch length minus one from `SR_CirQueueIncrMinusOne` and the
first slot from `SR_CIRCULARQUEUEENTRYINDEX`. It can submit another child.

QMD 4.1 and 5.0 use the same queue implementation. Submission and
dispatch can read one 384-byte descriptor across two discontiguous
pages. A latch arrival wakes the matching waiters in the same client
and GPU address space. With no waiter, it leaves one signal for the
next acquire. Channel-local CWD reference counters wrap at 16 bits.

The [PCI test](../../../tests/functional/pci/gb100.c) exercises these controls
and a prefilled queue with wrapping 31-bit inner GET and PUT counters.
The model indexes the ring modulo its capacity and retains the cursor until
the next copy or invalidation. Queues and ordinary grids share the
scheduling gate and incoming dependency counter. A producer may add
entries to a held queue. The last dependency must clear before a
consumer can run.

Completion returns queue credit, updates the inner
and outer counters, and follows outgoing edges. A full queue latches
overflow without overwriting pending entries. A drain restores producer
progress and retains the sticky overflow bit. A local dependency target
takes precedence. Cross-channel signals require a unique cached target
in the same client and shared GPU address space. These queue conventions
have synthetic coverage and have not been compared against silicon.

### Scheduling and command processing

Each compute channel lazily allocates an interpreter and preserves its
own CTAs, transfer cursors and fault state. The scheduler charges each
group for the quanta it uses. A larger requested timeslice or higher
interleave level increases the group's share of compute work. Channels
in the same group take turns. A preempt request yields a device callback
at an issue boundary. Pausing and resuming a group preserves the grid.
A single host thread executes at most two compute quanta per callback,
then services one command channel. Waiting for a semaphore or a page
fault leaves other channels runnable.

Both PCI paths decode incrementing, non-incrementing, immediate and
increment-once methods, legacy byte-addressed headers, subdevice masks
and segment termination. The native macro processor supports paired
integer ALUs, predicates, loops, branches, scratch state, data RAM,
parameter packets and FIFO reads. Macro outputs use the compute method
handler. Shadow RAM can track and replay state-setting methods. Macro
DMA transfers words between data RAM and GPU memory and supports
integer reductions. The handler rejects recursive calls and unknown targets.

C9B5 copies operate on pitch-linear buffers or rectangles in a selected
Z slice of a block-linear image. Source and destination layouts are
independent. A remap selects input components, constants or preserved
output bytes. Pixel copies translate both sides before committing a
pixel that crosses a page or a block boundary.

Host, copy and compute releases share the same store and reduction
logic. Timestamped releases use a 16-byte structure with a separate
32-bit or 64-bit payload. C9B5 also supports floating-point add, minimum
and maximum. A conditional interrupt compares the result with the 64-bit
threshold at byte 16 of the semaphore surface. An all-ones threshold
disables the notification.

### Interrupts and failures

The model prefers MSI-X entries 0, 1 and 2 for the first three
interrupt subtrees. CE0, CE1 and access counters can use entries 3,
4 and 5 respectively. Unprogrammed entries fall back to the subtree
and then entry zero. Masked messages stay pending in the PCI layer.
These assignments are an AEMU routing policy. C9B5 release-only and
copy commands publish their completion before signaling. A blocking
interrupt pauses the channel until the guest acknowledges its leaf.
The TensorRT quantization tests exercise nonblocking completion.

On R620 the driver registers system pages with `ALLOC_MEMORY` and binds
a device-scoped operational event listener. On channel failure the producer
writes one event and its Xid context through DMA, advances PUT, then sends
`POST_EVENT` over the GSP status ring. The driver drains the records
and returns both GET offsets. An outstanding notification covers further
records until that update. The model keeps the oldest records on overflow.
Events use an AEMU module signature. Hardware sensor telemetry and CPER
export are outside this path.

A terminal error stops the channel and publishes its Xid through
the registered RM notifier. AEMU preserves an earlier command mapping
fault (Xid 31) when errors propagate. A dependency failure at grid
completion reports Xid 13 for both NULL_GRID and ordinary EXIT.
An invalid method can instead report Xid 69. These classifications
describe the functional model. Use `-d gb100 -D gb100.log` to inspect
its command position, address and last issued PC. Add `gb100_cmd`
for a method trace with QMD addresses, held nodes, dependency counts
and successors. A fresh process can allocate another channel.

The compute method `REPORT_SEMAPHORE.TRAP` signals the non-stall GR
interrupt vector advertised by RM. It leaves the report buffer unchanged.
The TensorRT builder exercises this path during synchronization.

Each SM interpreter has a 1,024-entry direct-mapped SASS decode cache.
It fetches through the current GPU address space and compares both
64-bit words before reusing the opcode and operands. A converged warp
shares one PC until its lanes diverge. The decoder selects a warp handler
for common integer and floating-point operations, including IMAD,
ISETP, FFMA, DP2A and DP4A. Moves, special register reads, constant
loads and shared and global memory operations also use cached handlers.
[alu.c](alu.c) and [memory.c](memory.c) share register and predicate
accessors with the [control-flow interpreter](sass.c). Full and masked
warps use the same integer expressions. Source predicates are read before any destination predicate
changes. Uniform results can be computed once and broadcast to active lanes.

Instruction fetch and each data access mode have separate translation
caches, cleared before each device execution slice. The PCI paths cache
complete translated pages. GB100 reuses a local VRAM page for atomic
operations only after checking the leaf permissions. PCIe AtomicOps
still check each request. The 32-bit compare-and-swap path translates
every active lane before writing and returns the old words in lane order.
The host CUDA path caches the actual bounds of an allocation. A full warp can transfer contiguous 32-, 64- or 128-bit
elements together after checking every address and the whole span against
one mapping. Other accesses retain the per-lane translation and replay path.

With `STAT=1`, the `gb100` log
reports cache hits, fills and failed decodes when each compute channel is released.
The [profile reader](../../../tests/functional/b200/profile.py) summarizes
per-grid host time, instruction counts and global data accesses.

The model does not reproduce hardware preemption latency or firmware
context images. Arbitrary macro programs, exact hardware sampling rates,
peer AtomicOps, NVLink, SR-IOV and firmware authentication are outside this
subset. PCIe peer tests cover direct transfers. The NCCL 2.25.1
two-device AllReduce experiment did not complete initialization.
CUDA can report additional capabilities based on the architecture.
The functional shader clock (`%clock` and `%clock64`) counts issue steps
within a launch. `%globaltimer` spans launches and reports nanoseconds
from the guest clock or, for standalone CUDA, the host monotonic clock.
Hardware performance counters such as `%pm0` remain unsupported.

The ABI layouts come from NVIDIA's [R580 open kernel modules](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/580.196.11),
the [R620 operational event definitions](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/620.70.10/src/common/sdk/nvidia/inc/class/cl90d0.h)
and the [public hardware classes](https://github.com/NVIDIA/open-gpu-doc/tree/master/classes).
See [LICENSE.rm](LICENSE.rm) and [LICENSE.classes](LICENSE.classes).
Some private device properties, command sizes and clock field layouts
are empirical, informed by [nvdriver's RM controls](https://github.com/nvdriver/nvdriver/blob/c1121e078279c175d18726fef2dbaa60e727ce1a/src/nvidia/src/rmapi/gpu.rs).

The driver selects the protocol during boot. R580 and
[R595](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/595.91.07)
exchange queue indices through shared memory and negotiate VGX 43.19
or 45.3. [R620](https://github.com/NVIDIA/open-gpu-kernel-modules/tree/620.70.10)
uses the tagged FMC boot structure and msgq v2. Its 256 KiB command
ring and 512 KiB status ring use register counters. Unencrypted MCTP
messages carry GMCAPI or RM RPCs. The GMCAPI initialization exchange
uses NVKV records to report the board configuration and VGX 48.12.
The [GMCAPI system info keys](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/620.70.10/src/nvidia/interface/gmcapi/gmcapi_system_info.h)
identify the BAR addresses and a driver build string. The string is
diagnostic metadata. A valid GMC initialization still receives the modeled
VGX 48.12 layout, and each subsequent request must fit that protocol.
A new driver string alone does not establish compatibility.
The SM order query spans two RPC records. AEMU assembles the request
before answering with the corresponding sequence numbers.

All three interfaces share the GPU address spaces, channel scheduler
and compute model. The R620 driver can also ring the USERMODE doorbell
through the BAR2 aperture at PCI BAR3. GSP-RM and LibOS heartbeat
registers follow the guest GPU clock in milliseconds. See the
[driver checks](../../../tests/functional/b200/nvidia/README.md#r595-and-r620-drivers)
for tested versions and limitations.

## Single-grid capture

The [recorder](capture.c) attaches after launch setup in the host CUDA
adapter and the native `gb100-pci` scheduler. It snapshots the selected
grid shape, local and shared memory windows, texture pools, constant bank
descriptors and the complete parameter bank. It copies code, other
constants and data from the GPU virtual address space on first access.
The recorder bounds cached translations to the saved part of a 4 KiB
page. Separate CUDA allocations in one page can produce several records.
Before any completion semaphore writes, it saves the final bytes of
the regions written by the grid.

The [file format](snapshot.c) uses fixed-width little-endian fields.
The [standalone runner](../../../cuda/replay.c) maps recorded addresses
and checks access permissions, then uses the same scheduler and warp
interpreter. The capture excludes command queues, release effects,
interrupts and driver state. It can reproduce a compute fault such as
an unrecognized instruction. Use the [CLI instructions](../../../cuda/README.md#capture-and-replay-one-grid)
to collect a case.

Choose a grid whose inputs are stable and whose output buffers are
private during execution. Known overlapping grids, device launches,
device queues, global timer reads, device printing, page faults, virtual
aliases and individual accesses spanning two pages are unsupported.
The recorder cannot detect every concurrent CPU or copy-engine write.
A capture holds at most 512 MiB of initial and final region data combined
and at most 1,048,576 regions. No region buffers are allocated when
recording is disabled.

## Transport and launch

Both `-device b200-mmio` and `-device b200-pci` use the
[common accelerator registers](../README.md#aemu-command-registers)
and [B200 definitions](../../../include/aemu/b200.h). All fields are little
endian. On the platform device, addresses refer to guest DMA memory.
On PCI, BAR0 holds the registers and BAR2 maps 16 MiB of local memory.
GPU address `0x8000000000` corresponds to byte zero of BAR2, independent of
its CPU bus address. Other addresses use the function's DMA address space
and require bus mastering. The PCI endpoint supports INTx, MSI and one
MSI-X vector. Function reset cancels work and discards local memory.

Write MODE, BASE and COUNT, then write START to CMD. A single launch uses
COUNT 1. The launch modes converge on the same grid and warp state.

| MODE | BASE points to | Supported work |
| --- | --- | --- |
| 0, QMD | 256-byte aligned 384-byte v5.0 descriptor | GRID_CTA with program address, grid, block, shared size, constant bank 0 and optional one- or two-word semaphore release |
| 1, GPFIFO | 8-byte aligned array of COUNT entries | Main-level pushbuffers with CDC0 compute and C9B5 pitch-linear copy methods |
| 2, CUBIN | 8-byte aligned `AemuB200Launch` | One linked ELF64 SM100 kernel selected by name, packed parameters, dimensions and dynamic shared bytes |
| 3, MODULE | The same descriptor with `module` fields | Text section index, private module storage and packed parameters |

A direct QMD caller supplies constant bank 0, including block dimensions
at `0x360`, grid dimensions at `0x370` and the parameters at the kernel's
declared offset. For clustered launches the QMD dimensions count clusters.
The caller supplies CTA counts in the constant buffer and a matching
GPC cluster shape in the QMD. GPFIFO submission binds the classes with SET_OBJECT.
The compute path supports SEND_PCAS_A followed by a scheduling
SEND_SIGNALING_PCAS_B or SEND_SIGNALING_PCAS2_B. The copy path supports
one row or a pitched rectangular transfer. Work completes in submission
order. See the [freestanding example](../../../tests/functional/b200/guest.h).

CUBIN and MODULE accept a 16-byte aligned linked SM100 ELF of at most
64 MiB. The [shared loader](cubin.c) reads entry and module metadata,
initializes constant bank zero, and checks parameter size and block
constraints. Both direct transports and the host API use the kernel's
fixed cluster dimensions when present. Each direct dispatch gets a new
64-bit `%gridid` shared by all its blocks. Native QMDs retain the
driver-supplied constant bank. The guest supplies packed ABI bytes,
including 64-bit GPU addresses on i386. The host API also accepts an
argument array.

CUBIN selects a self-contained entry by a NUL-terminated name of at
most 75 bytes. MODULE selects `module.section` using the text section
index printed by `aemu-cuda --list`. For modules with globals or constant
banks 3 and 4, pass a separate 256-byte aligned GPU buffer in
`storage_lo` and `storage_hi` with its capacity in `storage_bytes`.
Set `initialize` for the first launch. The loader copies the initial data,
zeroes BSS and applies [supported data relocations](../../../cuda/README.md#module-formats). Clear
`initialize` and reuse the buffer to preserve state on later launches.
Each module instance needs its own storage. The [guest test](../../../tests/functional/b200/guest.h)
checks module state and grid IDs across repeated launches on each
transport. Fatbinary selection and optional
external PTX assembly are host features.

Poll STATUS or enable IRQ_ENABLE. Read ERROR, DETAIL, FAULT, PC, WARP,
CTA and INSN before acknowledging a fault. The default LIMIT is 2^24 work
units per submission, counting issued warp instructions, pushbuffer words
and copied rows. An unrecognized instruction, unsupported operation,
out-of-range memory access or exhausted budget stops the submission.
Earlier writes remain visible. ACK clears completion and RESET cancels work.

## Execution scope

* The scheduler admits whole clusters into a resident set of up to
  16 thread blocks (CTAs), with at most eight blocks per cluster.
  An independent CTA is a one-block cluster.
  Shared memory and thread counts bound simultaneous residency. Shared
  addresses and cluster barrier phases are local to each cluster. Grid
  synchronization uses the program's ordinary atomic and memory operations.
  Cooperative launches must fit the resident set. Cluster launch control
  can claim a cluster from the unissued portion of a non-cooperative grid.
  When the driver requests a preferred cluster and a smaller fallback,
  AEMU selects the preferred shape if it fits the model's launch
  limits. Otherwise it expands the fallback grid along X and Y by
  the QMD large-cluster multipliers, preserving the total CTA count.
  The whole grid uses one shape. `SR_CgaSize` selects the matching
  parameter table in the driver's constant bank. Ordinary dispatch
  and work cancellation consume the same grid.
  Each CTA has up to 1,024 threads in 32-lane warps. Ready warps issue
  in round-robin order across the resident set. A per-CTA mask skips
  inactive warps. Named and cluster barriers restore the corresponding
  bits when waiting lanes can resume. Threads have
  individual PCs, registers, predicates and lazily allocated local stacks.
  The launch snapshots constant bank zero. Up to seven other banks use
  GPU addresses and bounds from the launch descriptor. Each warp also
  has uniform registers and predicates. Control flow includes branches,
  calls, returns, traps and reconvergence. Within a divergent warp,
  `YIELD`, `NANOSLEEP` and branches to the same instruction give other
  ready paths a turn. A forward `BRA.U` taken by the entire issuing
  group keeps that path ahead of siblings that reuse its reconvergence
  register. Ready lanes at the same PC issue together.
  The five lane comparison masks refer to all 32 lane positions, even
  during divergence. IDX, UP, DOWN and BFLY shuffles accept an immediate
  or register for both the lane selector and the segment control. VOTE
  and VOTEU compute a ballot over participating lanes and a separate
  ALL, ANY or EQ predicate. EQ succeeds when all votes agree, including
  when all are false. MATCH.ANY and MATCH.ALL compare 32- or 64-bit
  keys across active lanes. The engine reads all keys before writing
  the masks, so a result can reuse either half of a key register pair.
  Other warp operations include integer reductions and FP32 minimum and
  maximum reductions with absolute value and NaN controls. A warp barrier
  tracks its instruction address and live participant mask.
  Disjoint sets of lanes can synchronize independently.
* Integer operations include extended comparisons, carry propagation,
  bit reversal, masks, sign extension, packed halfword min/max and
  mixed-sign DP2A and DP4A, signed and unsigned VABSDIFF, and uniform
  register bit reversal and mask generation. PRMT accepts a register
  selector with either a register or a 32-bit immediate as its second
  data word. This form supplies lookup tables in llama.cpp's IQ4 and
  MXFP4 products. PRMT also supports the six specialized byte-selection
  modes. The interpreter uses SoftFloat for selected FP32, FP64
  and packed FP16/BF16 operations, including addition, multiplication,
  fused multiply-add and comparisons. FP16 addition, subtraction,
  multiplication and fused multiply-add support saturation to [0, 1]
  and flushing subnormal inputs and results to signed zero. Saturation
  maps NaNs to positive zero. FP16 and BF16 minimum and maximum support
  NaN propagation and `.xorsign.abs`. Packed comparisons return independent
  results in the two halves, either floating 1.0 or an integer mask for true.
  FHADD and FHFMA widen selected FP16 or BF16 halves and accumulate in
  FP32. VHMNMX reduces three sources independently in each half.
  Paired FP32 instructions handle scalar broadcasts, immediate operands,
  uniform registers, per-element sign controls and directed rounding.
  Integer saturation covers byte and halfword narrowing and selected
  signed add, subtract and multiply-add sequences. I2IP clamps two signed 32-bit integers to signed or
  unsigned 2-, 4-, 8- or 16-bit fields before packing. F2IP packs two
  saturated bytes with nearest-even rounding or truncation.
  The scalar path handles the other rounding directions for FP32 to
  UINT8. Integer conversions also support BF16 with 16-, 32- and
  64-bit signed and unsigned integers.
  Narrow MUFU forms select either half of an FP16 or BF16 register
  pair and reuse the FP32 function before rounding the result. They
  model values, without reproducing hardware approximation tables.
  MUFU.EX2 evaluates finite normal arguments with double-precision
  `exp2` and uses SoftFloat for FP32 rounding. Tests cover the zero,
  subnormal and overflow boundaries.
  F2FP also converts FP32 pairs to FP16 or BF16, including forms that
  merge one converted half into a register. TF32 conversion supports
  nearest-even rounding, truncation, ReLU and finite saturation.
  QADD4, QMUL4 and QFMA4
  operate on four packed elements with FP8 results. The decoder accepts
  the byte and nibble layouts emitted by the PTX 9.4 arithmetic probes.
  F2FP supports selected round-to-nearest, saturating FP32 conversions to
  E2M1, E2M3, E3M2, E4M3 and E5M2 pairs and unpacking to FP16. Conversions
  and Tensor Core operands share the same low-precision representations.
  UE8M0 scale conversion accepts pairs of FP32 or BF16 inputs with
  rounding toward zero or positive infinity. The shader exposes no sticky
  floating-point flags. Initializing inexact allows SoftFloat to use its
  host arithmetic path from the first eligible operation.
  MUFU includes high-word FP64 reciprocal and reciprocal square root
  estimates. FCHK conservatively selects the compiler's division helper.
  Estimates, rounding and special values can differ from hardware.
  The trigonometric functions use the host math library.
* Global and shared memory support loads, stores, 32- and 64-bit integer
  atomic operations and selected 128-bit exchanges and compare-and-swaps.
  Selected 256-bit global loads and stores use two independent groups
  of four registers. A replay checks the entire vector before writing
  either half.
  Global floating-point atomics and reductions add FP64 scalars and
  one, two or four FP32 values. FP32 forms distinguish flush-to-zero
  and subnormal-preserving addition. Packed FP16 and BF16 support
  addition, minimum and maximum on two, four or eight elements.
  The [atomic and bulk reduction paths](memory.c) share half-precision
  arithmetic. The interpreter validates all participating addresses
  before changing registers or memory. It serializes lanes at block,
  device and system scope. This functional schedule cannot test races
  or memory ordering. CUDA only guarantees atomicity per vector element.
  See the [PTX atomic operations](https://docs.nvidia.com/cuda/parallel-thread-execution/index.html#parallel-synchronization-and-communication-instructions-atom).
  The uniform `UREDGR` instruction performs one 32- or 64-bit integer add
  per issue for GPU- and system-scope `red.async.release.global.add`.
  The MMIO form is unsupported. `ATOMS.POPC.INC.32 RZ` performs one
  shared-memory increment per active lane, including lanes that target
  the same histogram bin. Ordinary prefetch and cache policy hints
  have no data effect. Flat accesses accept fractional and range-based
  L2 policies without adding the descriptor to the address. An async
  proxy fence drains queued transfers.
  LDGSTS copies complete at issue after all source translations succeed.
  For a partial `cp.async`, each lane reads only the requested prefix
  of a 4-, 8- or 16-byte fragment and zeroes the rest. A lane with an
  ignored source writes all zeros without translating the source.
  The following ARRIVES instruction credits the barrier with a transaction
  or an arrival. LDSM, STSM and MOVM share the warp
  permutation for transposed 8×8 half-word tiles. Byte fragments include
  16×16 transposed loads, 16×8 transposed stores and expansion of padded
  4-bit and 6-bit rows. LDSM and tensor copies share the unpacker.
* Shared memory is limited to 228 KiB per CTA. Peer accesses use the
  cluster rank in the upper address byte. The model tracks cluster barrier
  phases and separate arrival and transaction counts for memory barriers.
  A counted arrival consumes multiple pending slots. An arrival with
  `OPTOUT` also reduces the count reloaded at each phase change.
  Named barriers track waiting lanes separately and return the AND, OR or
  population count to each participant. Another barrier can complete
  before those lanes read their result. Asynchronous shared stores credit
  4, 8 or 16 bytes per participating lane. Sequentially consistent fences
  drain outstanding transfers. The interpreter uses a serial schedule
  for dependent launches on a stream.
* [Compute textures and surfaces](texture.c) use the image and sampler
  pools programmed by the guest driver on `gb100-pci`. The QMD selects
  separate or linked sampler indices. TLD fetches 1D buffer elements.
  TEX samples the base level of pitched and block-linear images with point
  or linear filtering, normalized or unnormalized coordinates, and clamp,
  wrap, mirror or border addressing. Supported formats have one, two or
  four components with 8/16/32-bit integer, 8/16-bit normalized or FP16/FP32
  data. SULD and SUST use byte offsets and support zero/discard, clamp
  and trap boundaries. Stores translate every active lane before writing.
  The copy engine and SMs share the [block-linear layout](internal.h).
  Mip chains, 3D and layered sampling, graphics and host texture object
  APIs are outside this path.
* The [transfer engine](transfer.c) and [host encoder](../../../cuda/tensor-map.c)
  share the [SM100 tensor map layout](tensor-map.h). The engine handles
  linear bulk copies and reductions, tiled Tensor Memory Accelerator
  (TMA) maps, selected 16-byte and 32-byte channel interleaves, 2D Gather4
  and Scatter4, and IM2COL loads and stores. Gather4 supports multicast
  with a separate barrier per CTA or a shared barrier per CTA pair.
  A multicast IM2COL load starts at the same pixel for each receiving
  CTA. Wide IM2COL loads use non-interleaved channels. They advance in
  width and wrap to the next image at fixed height and depth. W appends
  a halo to the requested pixels. W128 stores 128 pixels first, then
  interleaves the halos of four 32-pixel groups. A page replay resumes
  at the interrupted element. For FP16, the OOB NaN token is `0x7eff`,
  also used by [CUTLASS](https://github.com/NVIDIA/cutlass/blob/v3.9.2/include/cutlass/arch/memory_sm80.h).
  The functional model uses quiet NaNs with payload one for BF16, FP32
  and FP64. These payloads have not been checked on silicon. Packed
  FMA with the OOB modifier recognizes the corresponding FP16 and BF16
  tokens independently in each half. For packed
  `16U4_ALIGN8B` tiles, the contiguous dimension
  uses pairs of FP4 elements per byte. The model requires an even starting
  coordinate and an even contiguous extent. For non-interleaved,
  128-element-wide tiles, `16U4_ALIGN16B` and `16U6_ALIGN16B` loads
  place each group of 16 elements in a 16-byte shared slot. The transaction
  counts the 8 or 12 payload bytes. FP6 stores pack the low six bits
  of each shared byte. Tiled and linear reductions share the integer, FP16 and
  BF16 operations for addition, minimum and maximum. Tiled reductions also
  support unsigned 32-bit increment and decrement and integer bitwise
  operations. Loads with a transaction barrier post their byte credit
  after the last element. Tiled loads, stores and reductions accept
  ranks one through five with or without an L2 cache hint. On a fault,
  the transfer cursor stays at the failed element, even for a reduction.
  A compute context can queue eight transfers. Issue snapshots the
  descriptor and coordinates. The queue
  advances the oldest transfer by up to 256 bytes per scheduling step.
  Contiguous copies can share one transfer within the current translation,
  row, swizzle atom and scheduling budget. Reductions and format
  conversions still advance element by element. Each bulk commit advances
  the group count for earlier stores from the participating lanes in
  that warp. A wait permits the requested number of recent groups to
  remain pending. Loads use their transaction barriers independently.
  The model completes the read and write in one DMA slice, so both
  forms of bulk wait observe the same completion point. Proxy fences
  and exits still drain the queue. These bounds control
  host work and do not model hardware timing. Loads zero-fill out-of-bounds
  elements and credit the target barrier once per destination. Selected
  loads round FP32 to TF32. A multicast can target individual CTAs or
  pairs sharing a barrier owner. The owner receives a byte credit for
  each destination in the pair. Stores skip out-of-bounds elements.
  Linear bulk loads also support cluster multicast. Masked bulk stores
  repeat a 16-bit byte mask on every 16-byte chunk. A zero bit preserves
  the destination byte. Cache hints and L2 prefetch have no data effect.
  The same queue handles `UBLKCP.S.S` and integer `UBLKRED.S.S`.
  These read the issuing CTA's shared memory, write a cluster address
  and credit the destination barrier after the final slice. The
  [tile test](../../../tests/functional/b200/nvidia/tile.cu) exchanges
  two 512-byte ranges in both directions using one barrier per CTA.
* Tensor memory has 128 rows and 512 32-bit columns per CTA. The dense
  two-CTA FP16/BF16 and TF32 paths read swizzled shared tiles and
  distribute FP32 accumulators across both CTAs. MN-major TF32 uses a
  128-byte swizzle with 32-byte atoms and groups of four K lines. TMA
  and MMA share the address permutation. The 64-row single-CTA
  path uses [layout F and 16×64-bit loads](https://docs.nvidia.com/cuda/archive/12.8.1/parallel-thread-execution/index.html#matrix-fragments-for-shape-16x64b).
  There is no occupancy, hardware latency or data race model.
* [Shared dot products](dot.h) serve the warp and TMEM paths. Two
  finite FP16 inputs have an exact FP32 product. Dense FP16 dot products
  with normal or zero accumulators use FP32 additions in K order under
  round-to-nearest-even. The interpreter transposes the right operand
  once per tile so the compiler can vectorize across independent output
  columns. If an accumulator is exceptional, the whole row falls back
  to SoftFloat before any output changes. Other formats and sparse
  products also use SoftFloat.
  The [engine test](../../../tests/functional/b200/engine.c) compares
  both paths bit for bit, including subnormal half inputs. Integer MMA
  extends each signed or unsigned byte to 16 bits before the dot product.
  The sum fits in 32 bits. Saturating operations widen the sum before
  adding the accumulator. Other integer results wrap at 32 bits.
* [Warp matrix operations](matrix.c) include FP64 DMMA.8x8x4 and
  sparse FP16 and BF16 HMMA with K of 16 or 32. Sparse TF32 uses
  K of 8 or 16. The short shapes read metadata from one lane in each
  group of four. The long shapes use a pair of lanes. Dense IMMA.16816 and
  IMMA.16832 and sparse IMMA.SP.16832 and IMMA.SP.16864 support signed or unsigned
  byte inputs, 32-bit accumulation and optional saturation. HMMA.1688
  supports TF32, FP16 and BF16 inputs with FP32 accumulation. HMMA.16816
  with FP16 inputs supports FP32 and packed FP16 outputs.
  The functional model rounds packed results after each matrix instruction.
  The single-CTA `tcgen05` tests use dense, K-major, unswizzled shared
  operands for 128×8 outputs. They cover FP16 and BF16 (K=16), INT8 and
  FP8 E4M3/E5M2 (K=32), and FP4 E2M1 (K=64). The scaled cases use
  one UE8M0 factor per row for MXFP8, two for MXFP4 and four E4M3 factors
  for NVFP4. A single CTA can compute up to 256 output columns. The
  B scales occupy one TMEM column per 32 output columns. CUTLASS can
  start the scales two TMEM columns into a block for odd 192-column
  tiles. The top two scale address bits also appear in the descriptor.
  The model applies that byte selector only once.
  Unscaled `.kind::f8f6f4` products support FP16 and FP32 accumulators.
  With FP16 accumulation each MMA rounds the result to FP16 and stores
  it in the low half of a TMEM word. A subsequent MMA reads that rounded
  value. Block-scaled products use FP32 accumulators. Sequential
  accumulation can differ from silicon.
* [Tensor Core execution](tensor.c) reads dense A from shared memory
  or TMEM for selected forms. The shared descriptor and swizzle logic
  also serves `tcgen05.cp`, including scale broadcasts. Mixed FP4 and
  FP6 operations expand packed shared slots to the same values used in
  TMEM. Sparse operations use a compressed A, dense B and TMEM selectors.
  Sparse FP16, BF16, TF32, INT8, FP8 and MXFP8 products can read compressed
  A, dense B or both in MN-major order from shared memory. The TMEM
  selector order stays the same. FP16, BF16, INT8 and FP8 select two
  values per four. TF32 selects one per pair and requires the same
  128-byte swizzle with 32-byte atoms as dense MN-major TF32.
  The warp and TMEM paths convert pairs of TF32 selectors
  into the same two indices used by FP16. Sparse NVFP4
  selects two pairs per eight. The [paired-CTA tests](../../../tests/functional/b200/nvidia/cutlassSparse.cu)
  check block scales for NVFP4 and MXFP8 with MXFP4 or MXFP6.
  Ordinary MMA supports A collector reuse, output lane masks on unscaled
  forms and power-of-two scaling of the prior accumulator on selected
  floating-point forms. A disabled lane keeps its old TMEM values.
  A TMEM shift copies each row from its successor and preserves the last
  row in each 32-row partition. The fused `.ashift` form requires full
  partitions. Paired sparse MMA with 128 rows uses half partitions and
  rejects this modifier.
  Selected `tcgen05.mma.ws` forms support 32, 64 and 128 rows and
  four B collectors per CTA. Both collector paths snapshot the input
  before applying sign changes, block scales or masks. B reuse can select
  a shifted range within the snapshot. Zero-column masks have independent starting
  counts and phases for the one, two or four stripes. Applying a mask
  leaves the snapshot intact for subsequent uses. Copies and shifts
  take effect at issue. There is no asynchronous latency model.
* Tensor memory loads and stores share the fragment layout for
  `32x32b`, `16x64b`, `16x128b`, `16x256b` and `16x32bx2`. Pack and
  unpack forms combine or split adjacent 16-bit values. The two halves
  of `16x32bx2` use separate native instructions.
* [gen-sass.py](gen-sass.py) lists accepted operand and modifier forms.
  Validation covers the kernels below. Other compiler versions, instruction
  combinations, descriptor layouts and rounding corner cases may differ.

## Validation

From the AEMU source root, run `./configure` once, then
`make -C build -j8 check-accelerators` for the [GB100 bare-metal test](../../../tests/functional/accelerator/gb100-pci.h)
on all five targets. It uses the native PCI ID, checks the BAR1 size mask
and atomic requester bit, reads and writes high VRAM through PRAMIN, and
exercises D3hot, FLR and MSI. The separate [GSP protocol test](../../../tests/functional/pci/gb100.c)
uses synthetic DMA buffers. Neither needs a vendor driver or firmware.

The [fused attention test](../../../tests/functional/b200/blackwell.py)
assembles SM100a PTX, runs a single kernel and checks the 2,048 outputs
against CPU softmax and matrix products. It needs CUDA 12.8 `ptxas` for
assembly. The host executable itself requires no vendor runtime.
The examples below write generated files under `build/tests` by default.
Set `WORK_DIR` to choose a different parent directory.

```sh
make -C build cuda
python3 tests/functional/b200/blackwell.py --output "${WORK_DIR:-build/tests}/attention"
```

The [host test](../../../tests/functional/b200/engine.c) and
[freestanding guest](../../../tests/functional/b200/guest.h) share
[thirteen QMD workloads](../../../tests/functional/b200/qmd.h) with SASS
assembled from [kernels.ptx](../../../tests/functional/b200/kernels.ptx).
Run `make -C build check-engines` to execute them directly
against the engine with a private DMA address space. It also single-steps
SASS to inspect lane registers, predicates, uniform state and memory,
including a fault on the last lane of an atomic update or surface store.
It checks texture descriptor selection, register aliasing, filtering,
shared compare-and-swap predicates, disjoint warp barriers, divergent
paths, TMEM fragments, padded FP4 and FP6 transfers and zero rows with
nonfinite operands. A fault in the second queued transfer checks the
restart cursor and transaction count.
The [PCI test](../../../tests/functional/pci/gb100.c) queues 65 held
descriptors, invalidates one, adds another and checks the completion count.
It exercises queue overflow and reuse, cross-channel completion, fault
ring backpressure, both access buffers, and group scheduling. Other
cases allocate 300 address spaces, check the top of a 256 GiB framebuffer,
remap pixels across page and block boundaries, and test masked MSI-X
delivery. Synthetic msgq v2 rings cover the GMCAPI reply and split control
requests across both ring boundaries.
DMA denial and recovery after reset are covered separately. Only the
host toolchain is required. The [optional PTX tests](../../../cuda/README.md#validation)
compare assembled kernels with host arithmetic.

The guest repeats the workloads through `b200-mmio` and `b200-pci`.
It checks DMA, MSI, D3hot, FLR, malformed submissions and recovery under
both clock modes. The collective test copies four tiles into shared memory, checks their
per-lane layout and verifies four different warp reductions. The atomic
test checks both the returned words and memory after exchange and
successful and unsuccessful compare-and-swap operations. Other cases
exchange data between paired CTAs, check FP32 addition and maximum with
immediate operands, exercise a second completion semaphore and verify
local memory and indexed constant loads on all five architectures.
The integer division test checks quotients and remainders for runtime
strides, including the register-pair addend of `IMAD.HI`.

The optional [Stories260K inference test](../../../tests/functional/b200/nvidia/README.md#stories260k-inference)
drives the same interpreter through the NVIDIA Linux driver. It keeps
pretrained weights and the key/value cache on the device across steps.
The [llama.cpp test](../../../tests/functional/b200/nvidia/README.md#llamacpp)
uses the upstream CUDA backend for prompt processing and generation.

```sh
python3 tests/functional/accelerator/check.py --build-dir build
```

To include complete ELF images and the Blackwell Tensor Core tests,
assemble the PTX once with CUDA 12.8.1 `ptxas` (tested with 12.8.93).
The test checks the outputs against integer reference calculations.
The [sparse TF32 case](../../../tests/functional/b200/sparsity.ptx.in)
runs a 128 × 8 output tile with both metadata selectors. Rebuild
`workloads.cubin` after changing the PTX templates.

```sh
work=$(realpath -m "${WORK_DIR:-build/tests}/b200-example")
python3 tests/functional/b200/assemble.py --output "$work"
export B200_CUBIN="$work/workloads.cubin"
python3 tests/functional/accelerator/check.py --b200-cubin "$B200_CUBIN"
```

Optionally compile the [CUDA C++ kernels](../../../tests/functional/b200/native.cu)
for the Linux guest. They use vector FMA, a 2D grid for matrix multiplication,
`nvcuda::wmma` for FP16 matrix multiplication, a device function call and
an intentional `__trap()` followed by a successful resubmission. The compiler
runs offline.

```sh
nvcc -arch=sm_100a -O3 -cubin tests/functional/b200/native.cu -o "$work/native.cubin"
export B200_CUDA_CUBIN="$work/native.cubin"
```

Use a [Linux smoke kernel](../../../README.md) and external initrd. If
`B200_CUBIN` is unset the build script invokes `PTXAS` (default `ptxas`).
Leave `B200_CUDA_CUBIN` unset to skip the extra C++ module. The guest
opens the first PCI slot via sysfs, requests FLR, maps the two BARs, copies
the complete images to local memory, runs the checks and powers off.

```sh
arch=x86_64
out="${WORK_DIR:-build/tests}/b200-example/linux-$arch"
export B200_TEST=1
tests/functional/linux-boot/build.sh "$arch" /path/to/linux-7.2.2 "$out"
tests/functional/linux-boot/run.sh "$arch" "$out" "build/aemu-system-$arch"
DETERMINISTIC=1 tests/functional/linux-boot/run.sh "$arch" "$out" "build/aemu-system-$arch"
```

## Sources and regeneration

The [NVIDIA PTX ISA](https://docs.nvidia.com/cuda/archive/12.8.1/parallel-thread-execution/index.html)
specifies the source operations and fragment layouts. The
[CUDA Binary Utilities manual](https://docs.nvidia.com/cuda/cuda-binary-utilities/index.html)
and `nvdisasm` were used to check the native instructions.
NVIDIA's [compute](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/compute/clcdc0.h),
[QMD v5](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/compute/clcdc0qmd.h),
[GPFIFO](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/host/clc76f.h)
and [copy](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/dma-copy/clc9b5.h)
class definitions describe the submission fields. See [LICENSE.classes](LICENSE.classes).
The [Blackwell texture headers](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/620.70.10/src/common/sdk/nvidia/inc/class/clcb97tex.h)
define the descriptor fields. The [CUDA filtering rules](https://docs.nvidia.com/cuda/archive/12.8.1/cuda-c-programming-guide/index.html#linear-filtering)
specify eight fractional bits for interpolation weights.

[PantheonSim](https://github.com/pantheongpu/pantheonsim/tree/ef08aae3a697ecdb66a113d34f928af6bc39d900)
was used to cross-check instruction semantics and as an optional
[differential reference](../../../tests/functional/b200/nvidia/README.md#differential-testing).
The TMA descriptor fields were checked with the guest driver's
`cuTensorMapEncodeTiled` and `cuTensorMapEncodeIm2col` calls and actual
cuBLAS and CUTLASS submissions.

The generated decoder and opcode enumeration use a pinned, independently derived
[blackwell-isa database](https://github.com/kacper-daftcode/blackwell-isa/tree/21f7530792b276a4f17a3a963f82a5b42aa08b4f)
under its [MIT license](LICENSE.sass). The generator checks its SHA-256.
It accounts for register fields and scheduling hints and specifies the
observed register forms for the supported Tensor Core instructions.

```sh
rev=21f7530792b276a4f17a3a963f82a5b42aa08b4f
work=$(realpath -m "${WORK_DIR:-build/tests}/b200-example")
mkdir -p "$work"
curl -fL "https://raw.githubusercontent.com/kacper-daftcode/blackwell-isa/$rev/sm100a.json" -o "$work/sm100a.json"
python3 hw/accel/b200/gen-sass.py "$work/sm100a.json"
python3 tests/functional/b200/assemble.py --output "$work" --fixtures tests/functional/b200/samples.h
```

The optional [database scan](../../../tests/functional/b200/scan.py) compiles
the checked-in decoder, sends it one base word per database modifier
group, and lists unmatched words with `--missing`. A base word can have
placeholder operands. Many groups describe memory access policy variants
of the same instruction. The counts are useful for selecting further
probes and do not measure application coverage.

```sh
python3 tests/functional/b200/scan.py "$work/sm100a.json" --missing > "$work/forms.txt"
python3 tests/functional/b200/scan.py "$work/sm100a.json" --log "$GPU_LOG"
```

Set `GPU_LOG` to a `gb100.log` from a `STAT=1` guest run. The second report
counts issued warp instructions by execution operation. Several encodings
can share one operation. Use the [CUBIN scan](../../../cuda/README.md)
to count statically decoded words in specific applications.
