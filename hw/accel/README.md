# System accelerator models

The system machines support fixed platform devices and PCIe endpoints.
They share a guest clock and access the machine's physical RAM. The system
emulator advances work in bounded slices on the same thread as the CPU. A guest can poll for completion or wait for an interrupt.
Inactive devices have no deadline. Workload timing and counters describe
the functional model and cannot predict throughput on physical silicon.

## Discovery

Use [the model table](../../README.md#accelerators) to select the guest
protocol. The `Test devices` group in `-device help` contains the four
interfaces that accept AEMU commands. Use `-device b200-pci,help` to
find the model for the NVIDIA driver. Test devices and driver interfaces
can coexist. Each occupies a separate platform slot or PCI function.

Add platform devices with `-device mi300x-mmio`, `-device b200-mmio`, `-device wormhole-mmio` and
`-device ethos-u65-mmio`. They share 0x1000-byte slots with VirtIO-MMIO devices
in command-line order. For example, `-device virtio-rng-mmio -device ethos-u65-mmio` on AArch64
places the NPU at 0x0a001000 on SPI 17. Use the firmware description or
the Monitor memory map to locate a device.

`-device mi300x-pci` adds an [MI300X PCIe endpoint](mi300x/README.md)
with PCI ID `1002:74a1`, an ATOM expansion ROM and a
[management controller](../../tests/functional/mi300x/SMU.md).
`-device b200-pci` adds the [SM100a engine](b200/README.md) with AEMU
PCI ID `1234:b200` and a 16 MiB memory window.
Use `-device gb100-pci` for the separate [experimental NVIDIA R580 driver
interface](../../tests/functional/b200/nvidia/README.md) with PCI ID
`10de:2901`. It shares the SM100 interpreter with the AEMU transports.
`-device wormhole-pci` adds a [Wormhole PCIe endpoint](#wormhole-pcie)
with PCI ID `1e52:401e`. PCI functions receive separate bus addresses and
BAR windows, so adding one leaves platform slot numbering unchanged.
With PCI enabled, x86 routes wired interrupts through the I/O APIC,
LoongArch uses PCH-PIC and EIOINTC, and RISC-V uses APLIC and IMSIC.
The following tables describe platform devices in the default configuration.

| Board | Slot 0 base | Interrupts in slot order |
| --- | --- | --- |
| i386, x86_64 | `0xfeb00000` | PIC 5, 6, 7, 3 |
| AArch64 | `0x0a000000` | GIC SPI 16–23 (INTIDs 48–55) |
| LoongArch64 | `0x1f000000` | CPU inputs 8, 9, 6, 5, 4, 3, 2 |
| RISC-V64 | `0x10001000` | PLIC sources 2–9 |

| Device | DT compatible | ACPI HID |
| --- | --- | --- |
| MI300X | `aemu,mi300x` | `AEMU0001` |
| Wormhole B0 | `aemu,wormhole-b0` | `AEMU0002` |
| Ethos-U65 | `arm,ethos-u65` | `AEMU0003` |
| B200 | `aemu,b200` | `AEMU0004` |

Platform registers take aligned 32-bit little-endian accesses. DMA addresses are
guest physical addresses in writable RAM. AEMU refuses DMA to ROM, holes and
MMIO. Each device owns its state. Reset discards ongoing work, without
undoing writes already made to guest RAM. Checkpoints exclude these devices.

## AEMU command registers

The MI300X, Wormhole and B200 platform devices and B200 PCI BAR0 share the
[command and completion registers](../../include/aemu/accelerator.h).
Small guests can exercise the engines without a vendor software stack.
The driver paths use [MI300X queues](../../tests/functional/mi300x-linux/README.md),
[Wormhole BARs](../../tests/functional/wormhole-linux/README.md) or
[GB100 channels](b200/README.md#nvidia-driver-interface).

| Offset | Register | Use |
| --- | --- | --- |
| 0x00 | ID | MI300X `0x74a11002`, Wormhole `0x401e1e52`, B200 `0xb2001234` |
| 0x04 | VERSION | Bridge ABI version 1 |
| 0x08 | STATUS | Idle 0, BUSY 1, DONE 2, FAULT 4 |
| 0x0c | CMD | START 1, ACK 2, RESET 4 |
| 0x10 | IRQ_ENABLE | Bit 0 enables completion and error interrupts |
| 0x14 | IRQ_STATUS | Raw DONE or FAULT, including while masked |
| 0x18, 0x1c | ERROR, DETAIL | Error code and model-specific context |
| 0x20, 0x24 | BASE | Low and high words of the guest buffer address |
| 0x28, 0x2c | COUNT, COMPLETED | Requested and completed units |
| 0x30, 0x34 | FAULT | Low and high words of the fault address |
| 0x38, 0x3c | STEPS | Device work units completed this submission |
| 0x100 and above | Device registers | Model-specific settings and progress |

1. Prepare RAM buffers and program BASE, COUNT and the device registers.
   Finish writes to input memory before ringing the doorbell.
2. Optionally enable interrupts. Write START to CMD. It clears any previous
   completion. While BUSY only RESET and IRQ_ENABLE take effect.
3. Wait for DONE or FAULT. On failure read ERROR, DETAIL and FAULT before
   resubmitting. ACK returns to idle and clears the interrupt. RESET also
   restores device registers and internal memory to power-on state.

### Blackwell B200

Choose a QMD, GPFIFO or linked CUBIN launch with the MODE register.
See the [SM100a model](b200/README.md) for the supported instructions,
memory layout, test inputs and limits of driver compatibility.

### AMD Instinct MI300X

BASE points to a 64-byte aligned array of 64-byte HSA kernel dispatch
packets. COUNT counts packets. Each packet references an AMDHSA kernel
descriptor via `kernel_object`. The 64-byte descriptor points to a 256-byte
aligned gfx942 entry point using a signed relative offset. All code, kernel
arguments, data and optional signals must be accessible in guest RAM. The
guest is responsible for loading and relocating code objects.

Dispatches execute in order, with one resident work-group of at most 1024
threads. Its wave64s share up to 64 KiB of LDS and issue in round-robin
order. The per-thread private allocation is limited to 16 KiB. Flat LDS
and private pointers use apertures `AEMU_MI_LDS_BASE` and
`AEMU_MI_PRIVATE_BASE` plus a byte offset within that allocation. Global
memory uses guest RAM directly. There is no discrete HBM allocation or GPU
page-table walk. A non-null completion signal refers to an aligned ROCr
user signal, whose value is decremented after the dispatch.

[MI300X registers](../../include/aemu/mi300x.h) provide the optional queue
pointer, an instruction limit (default 2^26 per submission) and the current
PC, wave index and work-group coordinates. The interpreter implements a
subset of scalar and vector arithmetic, EXEC/VCC predication, branches,
barriers, LDS, memory operations, atomics and matrix instructions. MFMA and
sparse SMFMAC use the instruction's distributed wave layout. Floating-point
dot products use successive fused multiply-adds. Rounding, denormals and
special values can differ from the hardware pipeline. Buffers support
linear, unformatted addressing. GDS and debug traps are outside the model.
The [gfx942 target uses FNUZ](https://rocm.docs.amd.com/projects/ai-ecosystem/en/latest/optimization/workload-optimization.html)
for FP8 and BF8. In these formats 0x40 encodes one, 0x00 encodes zero
and 0x80 encodes NaN. Both the VALU and the matrix unit use these rules.

An unsupported instruction reports BAD_INSN.
Inspect the PC and DETAIL (first instruction word) to locate it.
[Guest example](../../tests/functional/accelerator/mi300x.h).

The instruction numbers come from AMD's [machine-readable
ISA](https://gpuopen.com/machine-readable-isa/). The generated table
and its [MIT license](mi300x/LICENSE.opcodes) are included. To refresh
the table after changing the decoder, run
`python3 hw/accel/mi300x/gen-opcodes.py /path/to/amdgpu_isa_cdna3.xml`.
The reference XML has SHA-256
`af24feb95c9230a87f694c814b0035e7448a57f8503b059f0282dba1e5f20d9c`.
See the [AMDHSA ABI](https://llvm.org/docs/AMDGPUUsage.html) for descriptor
fields and the [matrix calculator](https://github.com/ROCm/amd_matrix_instruction_calculator)
for lane layouts.

### Tenstorrent Wormhole B0

Each instance models one N150-style chip. The grid contains 80 physical
Tensix tiles, with one harvested row reported by the board profile.
Each compute tile has five RV32 cores and 1464 KiB of L1. The six DRAM
channels each reserve 2 GiB of virtual address space on first use of
the chip. Unused memory stays demand-paged. Reset releases all chip storage.

The [vendored interpreter](wormhole/ttsim/README.aemu.md) is a GNU C11 port
of Tenstorrent's Wormhole B0 simulator. Both interfaces share its tile
state, RV32IM and Tensix decoders, vectorized matrix operations, NoC
routing, DRAM channels and DMA engines. AEMU builds it from C sources
and Python-generated headers. It requires no C++ toolchain, external
simulator library, physical device or firmware image.

#### Wormhole platform interface

Use `-device wormhole-mmio`. Set [OPERATION, COORD and ADDRESS](../../include/aemu/wormhole.h). READ
copies device data into RAM at BASE. WRITE copies from RAM. COUNT is a
byte length up to 16 MiB, subject to the target window's own limits.

| Operations | ADDRESS and COORD |
| --- | --- |
| TILE_READ, TILE_WRITE | Local address and physical NoC 0 coordinate `x \| (y << 6)` |
| BAR_READ, BAR_WRITE | Address in the chip's private BAR address space |
| CONFIG_READ, CONFIG_WRITE | Aligned endpoint config offset in the first 4096 bytes, COUNT 4 |
| STEP | COUNT chip clocks. BASE, COORD and ADDRESS are ignored |

BAR0 initially starts at 0x100000000 (512 MiB), BAR2 at 0xc0000000
(1 MiB) and BAR4 at 0x800000000 (32 MiB). These addresses are passed to
the bridge, separate from guest physical addresses. BAR0 provides the
programmable TLBs used to access NoC targets. BAR2 includes DMA registers.

Upload an RV32 program to L1 on tile (1,1), clear the BRISC reset bit
in SOFT_RESET_0 at 0xffb121b0, then issue STEP. The cores and Tensix
pipelines advance only during STEP. Read CLOCK at 0x110/0x114 for the
cumulative clock. The [guest example](../../tests/functional/accelerator/wormhole.h)
uses the BAR2 DMA engine, issues Tensix instructions and checks MVMUL
results through the debug array. A second instance has independent RAM,
IRQs and clocks. There is no inter-chip Ethernet link.

Rejected operations report a bridge fault. The interpreter has the upstream
model's coverage limits, including unsupported SFPLOADMACRO modes.
See the [Wormhole B0 ISA](https://github.com/tenstorrent/tt-isa-documentation/tree/main/WormholeB0).

### Wormhole PCIe

Use `-device wormhole-pci` for direct PCI configuration, BAR and DMA
transactions. A guest can bring up the endpoint through the
[Tenstorrent Linux driver](https://github.com/tenstorrent/tt-kmd).
The guest receives the BAR addresses through PCI configuration space.

| BAR | Size and type | Main uses |
| --- | --- | --- |
| 0 | 512 MiB, 64-bit prefetchable | Programmable 1, 2 and 16 MiB NoC TLB windows |
| 2 | 1 MiB, 32-bit | Host↔device DMA channel 0 and iATU address translation |
| 4 | 32 MiB, 64-bit prefetchable | System registers including TLB programming and ARC control |

The guest enables memory decoding and bus mastering through PCI Command.
An outbound iATU entry translates a NoC access through the PCIe tile to
guest RAM. Each DMA transfer is bounded to 16 MiB. The DMA engine writes
its IMWR completion to memory or signals the programmed MSI vector when
the address and data match. A failed DMA sets master abort in PCI Status.
Unsupported BAR transactions set target abort. The guest clears each
latched status bit by writing one to it.

The model supplies the ARC management interfaces that software uses for
probe and board telemetry. It implements legacy scratch-register messages
and a queue of eight 32-byte requests with a separate response ring in
ARC CSM. Both paths service the ARC IRQ0 doorbell. The queue supports
TEST, GET_AICLK, power-state acknowledgements and error responses. This
models the observable exchanges without running a management processor
or simulating power transitions. The [bare-metal PCIe example](../../tests/functional/accelerator/wormhole-pci.h)
shows the access sequence, including loading a BRISC kernel by DMA.

#### Wormhole FAQ

**Which interface needs an explicit clock step?**

The `wormhole-mmio` platform device advances only on STEP commands. This lets a
guest examine state between instructions. On `wormhole-pci`, releasing
a tile core from reset starts automatic clocking. Active cores and pipes
run in bounded slices until idle. There is no STEP register on this path.

**Can the same program use both interfaces?**

The [BRISC and Tensix kernel](../../tests/functional/accelerator/wormhole-kernel.h)
runs unchanged through either interface. Guest software must use the host
interface it selected. Creating both devices gives two independent chips.
Each PCIe endpoint needs 545 MiB of BAR space plus alignment. Its
prefetchable 512 MiB BAR0 and 32 MiB BAR4 can use the
[high PCI memory window](../../README.md#pcie). The 1 MiB register
BAR2 stays below 4 GiB. Read both address words of BAR0 and BAR4.

## Arm Ethos-U65-256

The device uses the native APB register layout in the [Arm
TRM](https://developer.arm.com/documentation/102023/). The DT provides
the interrupt and both core and APB clocks. A Linux Arm guest built with
`CONFIG_DRM_ACCEL_ARM_ETHOSU=y` can submit jobs through `/dev/accel/accel0`.
The other boards expose the registers for direct programming.

Program the eight 40-bit BASEP region pointers at 0x80, command address
QBASE at 0x10 and QSIZE in bytes at 0x20. Write 1 to CMD at 0x08. Read
QREAD at 0x18 and STATUS at 0x04 for progress. Bit 1 indicates an IRQ,
bit 2 a bus fault, bit 4 a command error and bit 5 the end of the stream.
Write 2 to CMD to clear the IRQ. Reset after a bus or command fault.

The model runs DMA and kernels in order. It handles quantized convolution
and depthwise convolution with MLW weights, pooling, elementwise arithmetic,
broadcast, activation and NHWC or NHCWB16 data. A convolution can use up
to 32 MiB of compressed weights and 16 Mi decoded weights. The maximum
command stream is 16 MiB. This configuration has one core and no separate
external SRAM pool. Floating-point accumulation and dual-core command
streams are unsupported. Sigmoid and tanh use host math approximations. PMU
events are a subset and count functional work.

[Direct register examples](../../tests/functional/accelerator/ethos-u65.h)
and the [Linux guest](../../tests/functional/ethosu-linux/init.c) include
command streams generated using [Vela 5.3.0](https://pypi.org/project/ethos-u-vela/5.3.0/).
No compiler or weight encoder runs inside AEMU.

## Validation

From the AEMU source root, run `./configure` once, then
`make -C build -j8 check-engines` to test all four engines without a board.
The [host harness](../../tests/functional/accelerator/engines.c) submits
programs directly to the engines. It checks SM100a kernel results, data
exchange between two gfx942 waves, BRISC and Tensix output, and U65
saturating addition and max pooling. It shares program fixtures with
the guests. No guest compiler or vendor SDK is needed.

The freestanding test builds a small guest for each board using the
[guest toolchain settings](../../tests/guest_toolchain.py). It exercises
the platform models together with two Wormhole instances and checks
interrupt masking, faults, recovery and reset. A second guest tests
Wormhole PCIe enumeration, the ARC queue, iATU, two-way DMA, MSI
delivery and Tensix output. A platform chip remains attached alongside
the PCIe endpoint to check isolation. A third guest checks MI300X PCIe
VRAM access, AQL, PM4, SDMA, MSI-X and address translation. A fourth
guest runs SM100a kernels on both B200 transports, exercises the copy
engine and checks error reporting and recovery. All guests run in both
clock modes.

The [TT-Metalium examples](../../tests/functional/tt-metal/README.md) and
[TT-NN](../../tests/functional/tt-metal/README.md) run through the simulator
interface on the host. The [Linux TT-Metalium kernel test](../../tests/functional/tt-kernel/README.md)
uses the guest PCIe endpoint and an unmodified tt-kmd module.

```sh
make -C build -j8 check-accelerators
```

The [tt-kmd integration test](../../tests/functional/wormhole-linux/README.md)
builds an unmodified Linux driver as a guest module. It checks probe, SMC
requests, NoC access, DMA and the BRISC/Tensix workload through the
driver's userspace API. The guest module is only needed for that test.

To test the unmodified Linux DRM driver with an AArch64 cross compiler
and a Linux 7.2.2 source tree, run

```sh
export ETHOSU_TEST=1
out=build/linux-ethosu
tests/functional/linux-boot/build.sh aarch64 /path/to/linux-7.2.2 "$out"
tests/functional/linux-boot/run.sh aarch64 "$out" build/aemu-system-aarch64
```

The guest queries the NPU, creates and maps GEM buffers, submits DMA and a
two-channel convolution and waits on their output fences. Success requires
both result checks, `AEMU_INIT_OK`, guest poweroff and a zero exit status.
