# AEMU architecture

AEMU has five Linux targets, two execution modes and one interpreter
runtime. Both x86 targets use `target/i386/`. The other CPU families live
under `target/arm/`, `target/loongarch/` and `target/riscv/`.
See the [source map](README.md#source-layout) for file conventions,
[reference sources](docs/reference-sources.md) for specifications and
cross-checks, and [architecture decisions](docs/decisions/README.md) for
the reasons behind the boundaries below.

## From launch to execution

[main](util/emu-main.c) calls the [option parser](util/emu-options.c) and passes the configuration to the [interpreter frontend](accel/interp/frontend.c). The two execution modes differ at startup and when the guest traps.

| Stage | Linux user mode | System mode |
| --- | --- | --- |
| Input | Guest ELF, arguments and optional interpreter prefix | Machine, CPU model, RAM, boot images and devices, or a checkpoint |
| Address space | [Process mappings](linux-user/mmap.c) and [ELF loading](linux-user/elfload.c) | [Physical memory](hw/core/address-space.c), [I/O windows](hw/core/ioport.c) and board layout |
| Initial state | [Process startup](linux-user/start.c), ABI registers and the ELF entry or `PT_INTERP` | [CPU lifecycle](accel/interp/cpu-life.c), board realization, then device reset or [restore](migration/checkpoint.c) |
| Trap handling | [Linux ABI translation](linux-user/syscall.c), guest memory access and [signals](linux-user/signal.c) | Target exceptions, interrupt entry and the guest kernel |
| Exit or stop | Guest exit, signal, monitor or embedding call | Guest poweroff, monitor or embedding call |

The PC board has its own [boot path](hw/i386/boot.c). The other three
boards share [device tree boot](system/boot.c). The board plans MMIO slots,
IRQ routes and PCI windows in the machine's `MachineLayout`. Firmware and
[device attachment](hw/core/platform.c) consume that plan. `BootImage`
records the loaded range and entry point. Restore reconstructs the board
without loading a boot image.

## CPU selection and state

Each system binary links one [MachineClass](include/hw/core/machine.h).
The class describes the board's default CPU, boot settings, clock and
MMIO policy. The [PC board](hw/i386/pc.c) selects Haswell. Linux-user
and the flat core API use the target default. In all three paths the
[CPU model code](accel/interp/cpu-model.c) applies the selected preset,
then feature and property overrides, then validates the result. The first
catalog entry remains the comparison baseline for `-cpu help`.

[CPU creation](accel/interp/cpu-life.c) allocates one `ArchCPU` per instance.
Each family's `cpu.h` defines the concrete type. Its first two members are
the common [CPUState](include/exec/interp-cpu.h) parent and the target's
`CPUArchState` environment. The parent holds the interpreter runtime and
pending exception. The environment holds the PC and registers. The
[conversion helpers](include/exec/cpu-container.h) check the layout at
compile time. Use `cpu_env()` to access the registers and `env_cpu()` or
`env_archcpu()` to reach the parent or concrete processor.

Keep model configuration separate from registers the guest can change.
On x86, [feature words](target/i386/cpu-features.h) use QEMU's
`FeatureWord` names and CPUID bit positions. Test a capability with
`x86_has()`. Check CR4 and XCR0 separately when an instruction requires
OS support.

On AArch64, [one catalog](target/arm/cpu-models.inc) supplies the CPU name,
cache geometry, device tree identity and ISA initializer. The initializer
and CPU switches build [ARMISARegisters](target/arm/cpu-features.h).
Use `dc_isar_feature()` in the interpreter and `isar_feature_aa64_*()`
for capability queries. The Linux EL0 ID view filters those registers
without modifying them. Vector length maps describe supported sizes.
ZCR, SMCR and the effective lengths are guest state.

LoongArch keeps the native
`env->cpucfg[]` layout. RISC-V uses `RISCVCPUConfig` alongside the live
`misa` CSR. [Interpreter runtime](include/exec/run-state.h) holds execution
control, event deadlines and the system software TLB.

[Restore](migration/checkpoint.c) checks the machine, effective CPU
configuration, memory layout and device directory before reading RAM.
It then restores runtime and register state and loads the indexed device
sections. Only selectable bits may differ from the saved preset. An explicit `-cpu` also
pins those bits. When adding an extension, check the guest-visible ID,
instruction gating, `info cpu` and a checkpoint round trip.

## One CPU step

Linux-user and system mode are separate builds. The execution mode is
constant in each binary, while a system guest can change privilege at
runtime. Each target implements the same direct interface. The compiler
can inline `interp_cpu_irq_pending`, `interp_mmu_context` and
`interp_privilege` into the code that uses them. Model selection stays
outside the instruction loop.

The [fetch interface](include/exec/interp-memory.h) uses the current PC
and the minimum number of bytes required to decode an instruction. A
zero-size lookup requests a whole-page pointer for x86 replay. A missing
pointer falls back to incremental fetch. RISC-V checks the next parcel
only for a long instruction. Fetch uses execute permissions even when
data reads of the same address would fail.

The [run loop](accel/interp/exec-loop.c) checks events and stop conditions
before calling the target's `interp_step`. On success it commits the
successor PC and records retirement. A synchronous fault that prevents
retirement leaves the PC at the faulting instruction. `cpu_loop_exit()`
unwinds the decoder. The loop suspends instruction tracing before calling
`interp_cpu_deliver_exception()` for target exception entry, signal delivery
or an embedded core stop. The target handles traps that retire, such as
an AArch64 system-mode `SVC`, with their architectural return PC.

- The [word step](accel/interp/word-step.c.inc) shares fetch and dispatch
  across AArch64, LoongArch64 and RISC-V. RISC-V can fetch a second parcel.
- [x86](target/i386/interp/interpreter.c) shares variable-length decoding
  and replay between i386 and x86-64.
- [Register helpers](include/exec/gpr.h) expose operand accesses. The
  [control interface](include/exec/interp-control.h) gives tools a common
  way to inspect the CPU. Distinguish the executed PC from the resume PC.

For a new instruction, check feature advertisement, the disabled-feature
path, aliasing of source and destination, and fault behavior. Compare
the same binary with a [reference emulator](README.md#differential-instruction-tests).

## Hardware responsibilities

Use the table to locate the owner of a change before choosing a hook or adding state.

| Owner | Responsibility | Example |
| --- | --- | --- |
| Board | Placement, firmware description and wiring | [RISC-V](hw/riscv/spike.c) chooses interrupt routes |
| Machine | CPU and device lifetimes, physical memory, guest clock | [MachineState](include/hw/core/machine.h) |
| CPU | ISA state, translation, exception entry and wake rules | [Target hooks](include/exec/target.h) |
| Device | Registers, queues, work and completion state | [NVMe](hw/nvme/ctrl.c) |
| Transport | Configuration, bus access and notification | [VirtIO MMIO](hw/virtio/virtio-mmio.c) and [VirtIO PCI](hw/virtio/virtio-pci.c) |
| Backend | Host resources and data operations | [Raw and QCOW2 disks](block/README.md) |
| Timer | Track a deadline in guest time | [Device timers](hw/core/device-timer.c) |
| Event loop | Wait for host input and dispatch queued work | [Polling and deferred work](hw/core/event-loop.c) |
| IRQ line and controller | Carry a request and arbitrate delivery | [IRQ interface](include/hw/core/irq.h) |

For example, a VirtIO disk request starts with a guest queue notification.
The transport enters the [shared queue engine](hw/virtio/virtio.c).
The [block device](hw/block/virtio-blk.c) processes the request through the block backend. It accesses guest buffers through the device's [direct memory access (DMA) address space](include/hw/core/dma.h).

The transport reports completion through the wired interrupt or PCI
message path. The CPU checks delivery at an instruction boundary.

[MemoryRegionSection](include/hw/core/address-space.h) describes the
offset and contiguous span within a region. RAM, ROM, MMIO, PIO and PCI
BARs use the same bounds calculations. Ordinary RAM accesses keep a direct
pointer path. CPU accesses, debug reads and DMA apply their own access rules.

To narrow a failure, repeat the same request on both transports.

- If both read incorrect data, check the shared request handler and block backend.
- If only PCI fails, check base address registers (BARs), power state, bus mastering and interrupt routing.
- If only one board fails, compare its wiring with the resources Linux discovered.

## Adding a device

Register each selectable device in the [device list](include/hw/core/device-models.def).
It supplies the [kind enum](include/hw/core/device.h), [public names and
firmware identifiers](hw/core/device.c) and [attachment callbacks](hw/core/platform.c).
This keeps metadata available to standalone tools without linking the
device implementations. A missing bus entry makes that attachment
unavailable. The parser and Monitor use the same names.

Follow a model from its table entry to [platform attachment](hw/core/platform.c). Reuse the bus and backend
interfaces. Keep target-specific values in board code. Give the device
a reset path, teardown and explicit checkpoint policy. Check a second
instance as well as a single device to catch shared mutable state.
For PCI functions, test [power state, FLR and DMA](hw/pci/README.md).

[DeviceState](include/hw/core/qdev.h) tracks the instance, its parent,
children, timers and queued work. `DeviceClass` supplies lifecycle hooks.
The [lifecycle code](hw/core/qdev.c) quiesces all sources, resets device
state, then rebuilds outputs. Children enter reset before their parent
and leave after it. Teardown cancels work and removes timers before the
finalizer can release the device. The [lifecycle tests](tests/functional/pci/lifecycle.c)
cover failure, retry and reset ordering.

For accelerators, give each supported transport its own entry and use
`TEST_FOR` to link a test interface to its driver model. The
[MMIO adapter](hw/accel/attach.c) wires the device into a platform slot. The protocol
belongs to the interface. For example, `b200-pci` and `gb100-pci` use
different commands on the same bus. Both reach the SM100a interpreter.

The [shared accelerator code](hw/accel/accelerator.c) handles command
state, reset and bounded execution. The attachment supplies DMA, IRQ
routing and scheduling. Use `pci_timer_init` for work that must pause in
D3hot. An engine inside a driver channel can run under the channel's
timer. See [accelerator test paths](docs/changes-since-v0.2.0.md#interpret-accelerator-results).

Run `make check-engines` for the direct compute path and `make check-accelerators`
for the guest path. The [Monitor test](tests/functional/frontend/check_monitor.py)
instantiates every advertised model on each selected architecture and checks
the live topology against `-device help`.

## Direct CUDA on the host

The [host driver](cuda/driver.c) supplies one context with a private
[GPU address space](cuda/memory.c). The [runtime adapter](cuda/runtime.c)
maps nvcc host stubs to functions in [loaded modules](cuda/module.c).
The host driver and guest test transports use one [CUBIN loader](hw/accel/b200/cubin.c).
The NVIDIA guest driver submits QMDs through [GB100 channels](hw/accel/b200/channel.c).
The [QMD reader](hw/accel/b200/qmd.c) and CUBIN loader normalize launch
dimensions to a common `GridShape`. The [grid scheduler](hw/accel/b200/engine.c)
validates the shape and advances the same warp interpreter on every path.
See [kernel execution and fault boundaries](docs/decisions/0006-launch-and-replay.md)
for ownership of launch checks, context handles and completion.

A channel owns its GPFIFO cursor, queued dependencies, methods and copy
progress. The channel borrows a compute slot for an active grid, including
while it waits for fault replay. Each slot keeps a snapshot of the
launch context and a separate cursor for dispatch. A translated host
pointer expires at the end of the execution slice. The [GPU MMU](hw/accel/b200/mmu.c)
resolves addresses again after a page-table update.
Run `make check-cuda` for host API and ISA tests and `make check-accelerators`
for the two guest test transports.
