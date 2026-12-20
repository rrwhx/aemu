# AMD Instinct MI300X compute model

The system emulator offers two ways to run gfx942 wave64 kernels. Both
use the [same interpreter](../mi300x.c), AMDHSA kernel descriptors, kernel
arguments, work-group state, LDS and signal handling.

| Command line | Guest interface | Intended use |
| --- | --- | --- |
| `-device mi300x-mmio` | [Platform bridge](../../../include/aemu/accelerator.h), guest physical memory | Submit an array of AQL packets from a small guest |
| `-device mi300x-pci` | [PCI endpoint](../mi300x-pci.c) `1002:74a1`, class `038000` | Program rings directly or use Linux amdgpu and KFD |

The PCI model represents one AID, one XCC, 40 CUs, one SDMA engine and
192 GiB of local memory. The execution scheduler interleaves queues on a
single host thread. Each dispatch runs one work-group at a time, advancing
its wavefronts in round-robin order. The reported topology and clocks
describe the guest interface. They cannot predict hardware performance.

## PCI resources and addressing

| Resource | Size | Function |
| --- | --- | --- |
| BAR0/1 | 128 MiB | Prefetchable, banked VRAM aperture |
| BAR2/3 | 8 MiB | Queue, IH and media doorbells |
| BAR5 | 1 MiB | GC 9.4.3, SDMA 4.4.2, MMHUB, IH and management registers, MSI-X table and diagnostics |
| PCI expansion ROM | 4 KiB | Generated ATOM tables for Linux discovery |

The [public header](../../../include/aemu/mi300x.h) gives BAR5 byte offsets.
Index values in AMD register headers are dwords relative to the relevant
IP segment. AEMU creates the [IP discovery tables and ATOM BIOS](discovery.c)
in memory. The IP tables occupy the last 64 KiB of VRAM. Firmware staging
uses the top 4 MiB, including this reserved table area.

Each instance reserves a 192 GiB anonymous host mapping. Pages are allocated
on demand. The host must have enough virtual address space, and memory
written by a guest consumes host backing storage. A machine reset discards
the old pages and reinstalls the discovery tables. Queue resets preserve
VRAM. BAR0 initially maps bank zero. Set `AEMU_MI_VRAM_PAGE` to a bank number
to change this window. MM_INDEX, MM_INDEX_HI and MM_DATA also provide
32-bit indexed access to all VRAM.

[GPUVM](vm.c.inc) gives GC and MMHUB independent sets of 16 contexts.
VMID 0 routes the framebuffer at `AEMU_MI_VRAM_BASE` directly to local
memory. Below the framebuffer, direct mode uses guest physical addresses.
Linux programs VMID 0 for GART access. Process VMIDs require enabled page
tables. A walk supports 4 KiB pages, PDE leaves and GFX9 translate-further
entries. The SYSTEM bit selects guest RAM independently for tables and
leaves. System accesses use PCI bus mastering. Read, write and execute
permissions are checked on every access. The two hubs track their own
fault and invalidation registers.

## Submission and completion

The [register interface](registers.c.inc) selects a compute queue via
GRBM_GFX_CNTL. There are two MECs, four pipes per MEC and eight queues
per pipe. Program a 256-byte-aligned ring address divided by 256 in
CP_HQD_PQ_BASE and its high half. PQ_CONTROL encodes the base-two logarithm
of the ring length in dwords minus one. Enable the selected doorbell,
choose AQL or PM4 and activate the queue.

| Ring | Doorbell value | Supported operations |
| --- | --- | --- |
| AQL | Last published packet ID | Kernel dispatch, AND/OR barriers, AMD PM4 indirect buffer, user signals and event mailboxes |
| PM4 | Next dword index | Shader registers, direct and indirect dispatch, indirect buffers, memory writes, DMA, waits, cache maintenance and release fences |
| SDMA | Next byte index | Linear copy, write and fill, PTE generation, integer atomics, indirect buffers, register access, polling, timestamps, fences and traps |

Use a 64-bit doorbell store or write the high half first and the low half
last. The SDMA graphics, page and eight RLC queues have their own register
banks. The [packet processors](packets.c.inc) share ring bounds checks,
memory translation and bounded DMA transfers. An indirect buffer retires
before the parent ring advances. Coherent memory makes cache maintenance
synchronous.

Linux uses a privileged kernel queue (KIQ) to configure compute queues
and the HSA interface queue (HIQ). The [queue manager](queues.c.inc)
consumes v9 memory queue descriptors, resource masks and run lists.
MAP_PROCESS binds a PASID and page-table root to a VMID. MAP_QUEUES
assigns a resident hardware slot and reads the producer pointer.
UNMAP_QUEUES saves the read position of a managed queue on preemption.
Only resident workloads are supported. The model has no oversubscription,
mid-wave context save/restore or nested indirect-buffer chains.

The [interrupt handler](interrupt.c.inc) writes 32-byte SOC15 vectors to
IH ring 0, publishes its write pointer, then raises an interrupt. Compute
end-of-pipe and SDMA trap vectors carry the appropriate ring, VMID and
PASID. Direct users can leave IH disabled and target the queue's own
MSI-X vector. MSI and INTx are also available.

For direct guests, BAR5 at `AEMU_MI_DIAGNOSTIC` exposes queue completion,
faults, the current wave PC and instruction limits. GRBM_GFX_CNTL selects
the compute queue unless `AEMU_MI_SELECT_SDMA` selects an SDMA queue.
ACK clears a completion or lets the guest retry an unretired packet.
RESET discards the selected queue's state. These diagnostic registers are
AEMU extensions and are unnecessary for amdgpu.

## Firmware and scope

No GPU or vendor runtime is required on the host. Guest software using
amdgpu supplies its standard AMD firmware files. The model implements
selected command protocols in C. It does not execute these firmware
images or provide hardware trust guarantees.

- [PSP](psp.c.inc) parses boot image headers, processes GPCOM frames and
  stages IP images in the guest's TMR. Trusted applications are unsupported.
  Linux can log `LOAD_TA` and `UNLOAD_TA` with status `0xffff000a`.
- [SMU](smu.c.inc) handles mailbox requests, metrics, FRU and EEPROM
  transfers. The [SMU test notes](../../../tests/functional/mi300x/SMU.md)
  describe the simulated limits. UMC exposes per-channel ECC selectors
  with no injected memory errors.
- [VCN and JPEG](media.c.inc) support firmware setup, ring control,
  indirect buffers, fences and interrupts used during driver initialization.
  VCN handles session creation and destruction. Video and JPEG codecs
  are outside this model.

The ISA and packet sets are partial. Unsupported commands can stop the
affected queue. Device reset recovery, hardware fault replay, multi-GPU
fabric and the full ROCm application stack are outside the tested scope.

## Validation

From the repository root, configure AEMU once and run the [freestanding PCI workload](../../../tests/functional/mi300x/pci.h)
on all five system boards in both clock modes.

```sh
./configure
make -C build -j8 aemu-system-i386 aemu-system-x86_64 aemu-system-aarch64 \
    aemu-system-loongarch64 aemu-system-riscv64
python3 tests/functional/accelerator/check.py --build-dir build
```

The [scheduler test](../../../tests/functional/mi300x/queues.h) covers KIQ,
HIQ, a four-level GPUVM walk, a user PM4 packet wrapped in AQL, signal and
interrupt delivery, and queue removal. For Linux, see the
[direct ELF/HSACO test](../../../tests/functional/mi300x-linux/README.md)
and the [amdgpu, libdrm, KFD and ROCr tests](../../../tests/functional/mi300x-linux/KFD.md).

Register and packet definitions follow Linux's
`drivers/gpu/drm/amd/include/asic_reg`, `include/v9_structs.h`,
`amdgpu/soc15d.h`, `amdgpu/sdma_v4_4_2.c` and
`amdkfd/kfd_pm4_headers_{ai,aldebaran}.h`. AQL and signal layouts follow
ROCr's `hsa.h`, `amd_hsa_queue.h`, `amd_hsa_signal.h` and
`core/runtime/amd_aql_queue.cpp`.
