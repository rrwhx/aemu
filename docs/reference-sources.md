# Reference sources

AEMU checks its CPU and device models against specifications, Linux
interfaces and independent emulators. This page records those references,
the AEMU files they cover, and the boundaries of the implemented subset.
It complements [third-party sources and notices](third-party.md), which
records code provenance and licenses. Accelerator models and their
references are outside this page; see
[hw/accel/README.md](../hw/accel/README.md),
[cuda/README.md](../cuda/README.md) and the accelerator test guides.

Last review: 2026-12-20, covering the CPUs, Linux user ABI and all
non-accelerator system devices. "Checked" means that the implemented
subset was compared with the listed references and, where practical,
covered by the linked tests. It does not claim complete support for
optional architecture or protocol features.

## Source revisions

The subsystem sections give document numbers, editions and the relevant
parts of each specification. Paths into another project are relative to
its source tree. For AEMU code and regression tests, follow the links
into this checkout or [run the checks](#running-the-checks).

- [QEMU v11.2.0-rc4](https://github.com/qemu/qemu/tree/20c0565dea3cafee2ac9f1e9e28b4ee2b1df7746)
  is the import baseline in the [source manifest](../scripts/qemu-sources.json).
  The [import guide](qemu-derived-files.md) identifies AEMU's changes.
  Additional comparisons used upstream revisions
  [8465b64f4f8c](https://github.com/qemu/qemu/tree/8465b64f4f8c626e28d9a89373e4c9243ccc4be4)
  and [7223ad1c9ba3](https://github.com/qemu/qemu/tree/7223ad1c9ba358d5ead37c5b536061dfe2b3257c).
- [kvmtool](https://git.kernel.org/pub/scm/linux/kernel/git/will/kvmtool.git)
  at `4b4aceb1dae7f75c22b53d36a2f021f2a88ebeec` provides a second
  implementation of PCI, VirtIO, GICv2/GICv2m and PLIC.
- Linux 7.2.2 supplies the driver, device tree, boot and syscall ABI
  references. Linux 7.0.7 provides older-kernel regression coverage.
  See the [Linux boot guide](../tests/functional/linux-boot/README.md)
  for kernel inputs and commands.
- The x86 comparisons used [Bochs](https://github.com/bochs-emu/Bochs)
  `6433960d02bedd9717c6db8fbf008ca92b1915b8`,
  [XED](https://github.com/intelxed/xed) `65b44abb914477fa25fbe78f0dcc6abd4d6586f1`,
  [SimDE](https://github.com/simd-everywhere/simde) `0a3becb8c01f0307a7e4f91ec085a948f7a2a51e`,
  the [x86-64 psABI](https://gitlab.com/x86-psABIs/x86-64-ABI)
  `e1ce098331da5dbd66e1ffc74162380bcc213236` and Linux
  `07aa4b02beee4a457f4d96b3a26d1a51faa2538f`. XED was built with
  [mbuild](https://github.com/intelxed/mbuild) `1b437e409221a2b5703b4d8896baa20d43e4ba1a`.
- RISC-V firmware checks used OpenSBI 1.3 and the distribution's 1.8.1
  firmware. Networking checks used [libslirp](https://gitlab.freedesktop.org/slirp/libslirp)
  4.9.1.

## CPU architectures

### x86 (i386 and x86-64)

**AEMU:** [target/i386/cpu.h](../target/i386/cpu.h),
[target/i386/cpu-features.h](../target/i386/cpu-features.h),
[target/i386/target.c](../target/i386/target.c), `target/i386/interp/`,
[linux-user/i386/signal.c](../linux-user/i386/signal.c) and
[linux-user/i386/vm86.c](../linux-user/i386/vm86.c). Both targets share
the interpreter, decoder and CPU model catalog.

**References:**

- Intel 64 and IA-32 Architectures Software Developer's Manual,
  combined volumes 1, 2A–2D, 3A–3D and 4 (Sep 2026)
  ([Intel page](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html),
  [Volume 3 PDF](https://cdrdv2-public.intel.com/922486/325384-092-sdm-vol-3abcd.pdf)).
- Intel Architecture Instruction Set Extensions Programming Reference
  319433-063 (Nov 2026), Intel APX Architecture Specification 355828-009
  rev 9.0 (Aug 2026), Intel AVX10.2 Architecture Specification 361050-007
  rev 7.0 (Apr 2026), and the AMD/Intel ACE v1 and ACE v2/AVX10.3
  specifications.
- AMD64 Architecture Programmer's Manual, volumes 1–5 (AMD), for the
  x86-64 baseline and legacy semantics.
- Linux 7.2.2 `Documentation/arch/x86/boot.rst`
  ([HTML](https://docs.kernel.org/arch/x86/boot.html)), x86 UAPI headers
  and signal-frame definitions.
- The [Intel Xeon E0 specification update](https://www.intel.com.tw/content/dam/www/public/us/en/documents/specification-updates/xeon-with-800-mhz-system-bus-specification-update.pdf#page=8)
  for Nocona's signature, plus QEMU's
  [`target/i386/cpu.c`](https://github.com/qemu/qemu/blob/20c0565dea3cafee2ac9f1e9e28b4ee2b1df7746/target/i386/cpu.c)
  and Bochs's `bochs/cpu/cpudb/intel` model definitions.
- x86 cross-checks: QEMU `target/i386` (CPU models, helpers, Linux-user
  signal layout), Bochs `bochs/cpu` (CPU model and instruction oracle),
  XED `datafiles`/`src` (encodings), SimDE `simde` (vector semantics),
  and the x86-64 psABI.

**Checked:** CPU model identities, CPUID feature words, ISA-level
requirements and advertised extension switches; representative scalar,
vector, AVX-512, AVX10, AMX, APX, crypto, CET, PKU, MPX, UINTR and
user-MSR instruction behavior against the Intel/AMD documents and the
QEMU, Bochs, XED and SimDE checkouts above; Linux user signal frames,
ELF auxiliary values and vm86.

**Limits:** system MSR coverage is partial and VMX is unavailable.
Microarchitecture, cache timing and performance event counting are not
modeled; supported PMC indices read zero. Reference checks cover the
documented test set rather than every input for every instruction.

### AArch64

**AEMU:** [target/arm/cpu.h](../target/arm/cpu.h),
[target/arm/cpu-features.h](../target/arm/cpu-features.h),
[target/arm/cpu-models.inc](../target/arm/cpu-models.inc),
[target/arm/target.c](../target/arm/target.c),
[target/arm/timer.h](../target/arm/timer.h), `target/arm/*.decode`,
`target/arm/interp/` and `linux-user/aarch64/`.

**References:**

- Arm Architecture Reference Manual for A-profile architecture, ARM
  DDI 0487 ([Arm documentation](https://developer.arm.com/documentation/ddi0487/latest/)),
  together with the Arm SVE and SME architecture documentation.
- Arm Base System Architecture, DEN0094C 1.0C
  ([Arm documentation](https://developer.arm.com/documentation/den0094/c/)).
- Arm Cortex-A34 TRM r0p1 (ARM 100246_0001_00), Cortex-A73 TRM r0p2
  (ARM 100048_0002_05) and Cortex-A75 TRM r3p1 (ARM 100403_0301_00) for
  model, cache and MIDR cross-checks ([A34](https://developer.arm.com/documentation/100246/latest/),
  [A73](https://developer.arm.com/documentation/100048/latest/),
  [A75](https://developer.arm.com/documentation/100403/latest/)).
- Linux 7.2.2 `Documentation/arch/arm64/booting.rst`
  ([HTML](https://docs.kernel.org/arch/arm64/booting.html)), arm64 ID
  register/HWCAP definitions and signal-frame ABI.
- QEMU `target/arm` (especially `tcg/cpu64.c` profiles), QEMU's GIC and
  generic-timer models, and kvmtool `arm64/gic.c` and
  `arm64/gicv2m.c`.

**Checked:** A64 and AdvSIMD decoding and feature gating; preset MIDR,
cache geometry, device-tree compatible strings and feature sets against
the QEMU profiles and available model TRMs; SVE/SME register state and
vector-length rules; pointer authentication, BTI, GCS, MTE instruction
level, FP/AdvSIMD crypto and MOPS behavior in the range covered by
[the differential tests](../tests/tcg/check.py) and
[CPU model tests](../tests/functional/frontend/check_cpu.py).

**Limits:** EL2 virtualization, EL3/TrustZone, allocation tag checking
and MTE3, EL1 GCS and complete USCAT atomicity are not modeled. The
implemented instruction set is recorded by `-cpu help` and
[cpu-models.inc](../target/arm/cpu-models.inc); the presets are functional
subsets of the named cores.

### LoongArch64

**AEMU:** [target/loongarch/cpu.c](../target/loongarch/cpu.c),
[target/loongarch/cpu.h](../target/loongarch/cpu.h),
[target/loongarch/cpu-csr.h](../target/loongarch/cpu-csr.h),
[target/loongarch/target.c](../target/loongarch/target.c),
`target/loongarch/insns.decode`,
[target/loongarch/insns-extra.decode](../target/loongarch/insns-extra.decode)
and `linux-user/loongarch64/`.

**References:**

- LoongArch Reference Manual, volumes 1–3 and the LA v1.1/LSX/LASX
  processor documentation; [official LoongArch documentation](https://loongson.github.io/LoongArch-Documentation/).
  The processor checks also use the 3A5000 and 3A6000 manuals and
  volume 1 revision 1.10.
- Linux 7.2.2 `Documentation/arch/loongarch/booting.rst`
  ([HTML](https://docs.kernel.org/arch/loongarch/booting.html)),
  LoongArch UAPI and signal definitions.
- QEMU `target/loongarch` at the
  [pinned revision](https://github.com/qemu/qemu/tree/20c0565dea3cafee2ac9f1e9e28b4ee2b1df7746/target/loongarch).
  For AEMU coverage, see the [CPU model checks](../tests/functional/frontend/check_cpu.py)
  and the
  [LoongArch comparison tests](../tests/tcg/loongarch64/control.py).

**Checked:** LA464 and LA664 CPUCFG identity, device-tree compatible
string, baseline and LSX/LASX decoding, reciprocal estimates,
byte/halfword atomics, compare-and-swap and paired conditional stores.
The checks cover selected user and system state cases.

**Limits:** AEMU models 64-bit LoongArch guests and a single CPU. The
presets are implemented subsets of LA464/LA664 rather than full core
models; reference comparison covers the tested instructions and state,
not every encoding or optional feature.

### RISC-V64

**AEMU:** [target/riscv/cpu.c](../target/riscv/cpu.c),
[target/riscv/csr.c](../target/riscv/csr.c),
[target/riscv/cpu_helper.c](../target/riscv/cpu_helper.c),
[target/riscv/pmp.c](../target/riscv/pmp.c),
[target/riscv/isa-features.inc](../target/riscv/isa-features.inc),
`target/riscv/*.decode` and `linux-user/riscv/`.

**References:**

- RISC-V Unprivileged and Privileged ISA specifications
  ([ratified specifications](https://riscv.org/specifications/ratified/),
  [isa-manual](https://github.com/riscv/riscv-isa-manual)), the
  RVA22U64/RVA23U64 profiles and the extension specifications exposed by
  `isa-features.inc`, including the
  [CFI specification](https://docs.riscv.org/reference/isa/v20260120/priv/priv-cfi.html).
- RISC-V Advanced Interrupt Architecture 1.0
  ([repository](https://github.com/riscv/riscv-aia))
  and the [RISC-V PLIC specification](https://github.com/riscv/riscv-plic-spec);
  CLINT layout follows the SiFive CLINT/RISC-V ACLINT definitions.
- Linux 7.2.2 `Documentation/arch/riscv/boot.rst`
  ([HTML](https://docs.kernel.org/arch/riscv/boot.html)), RISC-V UAPI
  (including hwprobe), signal/ptrace definitions, and device-tree
  bindings for `sifive,plic-1.0.0`, `riscv,aplic` and `riscv,imsics`.
- OpenSBI 1.3 source and distribution 1.8.1 firmware, Spike's
  `riscv/encoding.h`; QEMU `target/riscv` and interrupt controllers;
  kvmtool `riscv/plic.c`; [the scalar and extension comparison suites](../tests/tcg/check.py).

**Checked:** preset feature publication in device tree and `riscv_hwprobe`,
MISA/CSR behavior, scalar FP/vector/vector-crypto/bitmanip instructions
and configuration switches, PMP and privilege transitions, H-extension
VS execution paths in the tested set, and PLIC/APLIC/IMSIC/CLINT
register and interrupt behavior against the specs, Linux drivers and
QEMU.

**Limits:** the RISC-V machine has one hart; APLIC is modeled for the
single hart's M/S domains with MSI delivery to the two IMSIC files (255
usable IDs each), without VS guest files or direct-delivery guest mode.
The PLIC has 32 sources and M/S contexts. Vendor encodings raise illegal
instruction. Extension checks cover the listed preset combinations, not
all optional extensions or every vector input. This work did not reboot
a full Linux guest inside RISC-V H mode.

### Linux user ABI, firmware and boot interfaces

**AEMU:** [linux-user/syscall.tbl](../linux-user/syscall.tbl),
[linux-user/syscall.c](../linux-user/syscall.c),
[linux-user/elfload.c](../linux-user/elfload.c),
[linux-user/proc.c](../linux-user/proc.c),
[linux-user/start.c](../linux-user/start.c),
[linux-user/mmap.c](../linux-user/mmap.c), per-target signal files under
`linux-user/`, [hw/core/boot.c](../hw/core/boot.c),
[hw/i386/boot.c](../hw/i386/boot.c),
[hw/i386/acpi.c](../hw/i386/acpi.c),
[hw/arm/virt.c](../hw/arm/virt.c),
[hw/loongarch/virt.c](../hw/loongarch/virt.c) and
[hw/riscv/spike.c](../hw/riscv/spike.c).

**References:**

- Linux 7.2.2 `include/uapi/`, per-architecture `arch/*/include/uapi/`,
  syscall tables, ELF auxiliary-vector and signal definitions; Linux
  boot documentation for
  [x86](https://docs.kernel.org/arch/x86/boot.html),
  [arm64](https://docs.kernel.org/arch/arm64/booting.html),
  [RISC-V](https://docs.kernel.org/arch/riscv/boot.html) and
  [LoongArch](https://docs.kernel.org/arch/loongarch/booting.html).
- Linux 7.3.9 [kernel parameters](https://docs.kernel.org/admin-guide/kernel-parameters.html),
  `arch/x86/boot/compressed/kaslr.c` (`choose_random_location`),
  `init/main.c` (`rdinit_setup` and initcall filtering), `kernel/trace/trace.c`,
  `lib/raid/raid6/algos.c`, `lib/raid/xor/xor-core.c` and `drivers/tty/pty.c`
  for the [default kernel command lines](../include/hw/core/machine-boot.h).
- ELF gABI and the x86-64 psABI for user-mode process startup.
- QEMU `8465b64f4f` Linux-user `maybe_do_fake_open`, `open_self_auxv`,
  `open_self_cmdline`, `open_self_maps_4` and the Arm, RISC-V and
  LoongArch64 `target_proc.h` handlers. Linux 7.3.9 Arm64 and LoongArch
  UAPI `asm/hwcap.h` supply the feature bit positions.
- Devicetree Specification
  ([documentation](https://devicetree-specification.readthedocs.io/en/stable/))
  and the Linux 7.2.2 bindings under
  `Documentation/devicetree/bindings/`.
- ACPI Specification (UEFI Forum), the UEFI Specification for the
  LoongArch EFI system-table/FDT handoff, and Arm Power State
  Coordination Interface (PSCI), DEN0022
  ([Arm documentation](https://developer.arm.com/documentation/den0022/latest/)).

**Checked:** syscall numbers generated from the local table (with the
QEMU cross-check via [scripts/gen-linux-syscalls.py](../scripts/gen-linux-syscalls.py)),
ELF loading, single-thread Linux-user process setup, signal frames and
FP/vector context; x86 real-mode-free startup and bzImage/ELF entry;
AArch64 Image plus DTB; LoongArch vmlinux plus EFI configuration table
and DTB; RISC-V OpenSBI/Linux Image plus DTB; PCI ECAM/ACPI MCFG or
device-tree resource descriptions. See the [ACPI table builder](../hw/i386/acpi.c)
for x86 firmware tables.

**Limits:** Linux-user supports one process and one thread; `fork` and
`clone` return `ENOSYS`, asynchronous guest signal delivery is
unavailable, and only the syscall and host-interface subset in
[README.md](../README.md) is provided. The firmware models generate the
specific tables and device trees described in the board files rather
than a general ACPI/AML or UEFI implementation.

## System devices

### PCI and PCIe

**AEMU:** [hw/pci/pci.c](../hw/pci/pci.c),
[hw/pci/config.c](../hw/pci/config.c),
[hw/pci/irq.c](../hw/pci/irq.c),
[include/hw/pci/pci.h](../include/hw/pci/pci.h) and the PCI host setup in
the board and ACPI/device-tree code; overview in
[hw/pci/README.md](../hw/pci/README.md).

**References:**

- PCI Local Bus Specification 3.0 and PCI Express Base Specification 6.0
  ([PCI-SIG specifications](https://pcisig.com/specifications)).
- PCI Bus Power Management Interface Specification 1.2 and the PCI
  Firmware Specification.
- ACPI Specification (MCFG, `_CRS` and S5) and the Devicetree PCI host
  bindings in Linux 7.2.2.
- Linux 7.2.2 `include/uapi/linux/pci_regs.h` and `drivers/pci/`
  (`pci.c`, `rebar.c`, `msi/`, `pcie/`).
- QEMU `hw/pci/` (`pci.c`, `pcie.c`, `msi.c`, `msix.c`) and
  `include/hw/pci/`; kvmtool `pci.c`, `x86/pci.c`, `arm64/pci.c`,
  `riscv/pci.c` and `include/kvm/pci.h`.

**Checked:** ECAM and CF8/CFC configuration access; PCI and PCIe
capabilities, PM 1.2 capability (D0/D3hot, `No_Soft_Reset`), FLR and
Device Serial Number; BAR sizing, relocation, 64-bit BARs, Resizable
BARs and expansion ROM; shared INTx, MSI and MSI-X table/PBA masking;
DMA power/bus-master gating and PCIe AtomicOps; the PCI_CFG indirect
access capability; ACPI MCFG and device-tree ECAM generation.

**Limits:** there is one root bus. Bridges to secondary buses, hotplug,
IOMMU translation, peer-to-peer DMA and link timing are omitted; only
D0 and D3hot are modeled, with D1/D2 writes left unchanged and D3cold/PME
outside the model. See [hw/pci/README.md](../hw/pci/README.md) for the
device-facing rules and [tests/functional/pci/check.py](../tests/functional/pci/check.py)
for the host tests.

### NVMe over PCIe

**AEMU:** [hw/nvme/ctrl.c](../hw/nvme/ctrl.c),
[hw/nvme/pci.c](../hw/nvme/pci.c),
[hw/nvme/ctrl.h](../hw/nvme/ctrl.h) and
[hw/nvme/README.md](../hw/nvme/README.md).

**References:**

- NVM Express Base Specification 1.4
  ([NVMe specifications](https://nvmexpress.org/specifications/)).
- NVMe over PCIe Transport Specification 1.0e (1 Jul 2024).
- PCI Express Base Specification 6.0 for PCI capabilities, MSI/MSI-X
  and power behavior.
- Linux 7.2.2 `include/linux/nvme.h`, `drivers/nvme/host/` (`core.c`,
  `pci.c`, `hwmon.c`) and the NVMe ioctl UAPI.
- QEMU `hw/nvme/ctrl.c`, `hw/nvme/pci.c` and
  `include/block/nvme.h`.

**Checked:** controller registers (CAP, VS, INTMS/INTMC, CC, CSTS, AQA,
ASQ/ACQ and doorbells), queue creation/deletion and shared completion
queues, PRP/PRP-list and SGL walks, Identify controller/namespace/list
formats, Get Log Page (error and SMART/health), Get/Set Features,
asynchronous events and abort, INTx/MSI/MSI-X behavior, flush/write-cache
handling, shutdown and controller reset. Status/enum values were checked
against Linux's `nvme.h` and QEMU's definitions.

**Limits:** one namespace (NSID 1), 512-byte logical blocks, and the
subset listed in [hw/nvme/README.md](../hw/nvme/README.md). Namespace
management, metadata/protection information, fused operations, dataset
management, controller memory buffers, persistent controller state and
flash-latency timing are not modeled. Checkpointing requires a machine
without PCI devices. The guest tests are
[tests/functional/nvme/check.py](../tests/functional/nvme/check.py) and
[tests/functional/nvme/queues.c](../tests/functional/nvme/queues.c).

### VirtIO core and transports

**AEMU:** [hw/virtio/virtio.c](../hw/virtio/virtio.c),
[hw/virtio/virtio-pci.c](../hw/virtio/virtio-pci.c) and
[hw/virtio/virtio-mmio.c](../hw/virtio/virtio-mmio.c).

**References:**

- OASIS VirtIO 1.2 specification
  ([HTML](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html)), especially
  Device Status/Feature Negotiation/Device Configuration, Virtio Over
  PCI Bus, Virtio Over MMIO, split virtqueues and device-type chapters.
- Linux 7.2.2 `include/uapi/linux/virtio*.h` and the matching drivers
  under `drivers/virtio/`, `drivers/block/`, `drivers/net/`, `drivers/char/`
  and `drivers/rtc/`.
- QEMU `hw/virtio/virtio.c`, `virtio-pci.c`, `virtio-mmio.c` and device
  frontends; kvmtool `virtio/core.c`, `virtio/pci*.c`, `virtio/mmio*.c`
  and device frontends.

**Checked:** device status resets and feature negotiation; common
configuration, ISR/notification, queue size/address/ready handling and
queue reset semantics; split-ring descriptor chains and indirect-flag
rejection; DMA validation and power/bus-master gating; bounded 8-request
processing slices, used-ring/index updates and notification suppression;
PCI MSI-X/INTx and MMIO interrupt-status/ACK behavior; device-config
width/alignment rules, including the width-matched MMIO config-write
correction in `d6ca294`.

**Limits:** AEMU implements the non-transitional modern transports
(VirtIO-MMIO version 2 and modern VirtIO-PCI capabilities) and does not
provide legacy interfaces. Queues are limited to 1024 entries and do not
accept indirect descriptors. Checkpoints are blocked when VirtIO
transports are present.

### VirtIO frontends, 9P and networking

**AEMU:** [hw/block/virtio-blk.c](../hw/block/virtio-blk.c),
[hw/net/virtio-net.c](../hw/net/virtio-net.c),
[hw/virtio/virtio-9p.c](../hw/virtio/virtio-9p.c),
[hw/virtio/virtio-rng.c](../hw/virtio/virtio-rng.c),
[hw/virtio/virtio-rtc.c](../hw/virtio/virtio-rtc.c),
[hw/virtio/virtio-stream.c](../hw/virtio/virtio-stream.c),
[fs/local-share.c](../fs/local-share.c),
[net/packet.c](../net/packet.c) and [net/slirp.c](../net/slirp.c).

**References:**

- VirtIO 1.2 device-type chapters and the Linux UAPI headers
  `include/uapi/linux/virtio_blk.h`, `virtio_net.h`, `virtio_9p.h`,
  `virtio_rng.h`, `virtio_rtc.h`,
  `virtio_console.h`, `virtio_vsock.h`, `virtio_ids.h` and
  `virtio_ring.h`.
- Linux 7.2.2 drivers for block, net, 9p, rng, console/vsock and
  RTC, including `drivers/virtio/virtio_rtc_*.c`, plus
  [Documentation/filesystems/9p.rst](https://docs.kernel.org/filesystems/9p.html)
  and the 9p net/filesystem implementation.
- QEMU `hw/block/virtio-blk.c`, `hw/net/virtio-net.c`,
  `hw/virtio/virtio-{rng,rtc}.c`, `hw/virtio/virtio-rtc-pci.c`,
  `hw/9pfs/` and `hw/char/virtio-console.c`; kvmtool `virtio/{blk,net,rng,9p,9p-pdu,console,vsock}.c`
  and `Documentation/virtio-console.txt`.
- [libslirp](https://gitlab.freedesktop.org/slirp/libslirp) for the
  user-mode network backend and the local packet-socket behavior for
  `fd=` connections.
- VirtIO RTC wire structures use the local Linux UAPI header
  [include/linux/virtio_rtc.h](../include/linux/virtio_rtc.h).

**Checked:** block read/write/flush and read-only/write-cache behavior;
net header handling, MAC feature and two queues; RNG partial-buffer
completion; RTC configuration/read/capability/cross-capability requests;
single-port console and single-connection vsock credit flow; 9P2000.L
request/reply encoding, fid and path confinement through `openat2`.
Device behavior is compared with the Linux drivers and QEMU/kvmtool
frontends.

**Limits:** each frontend advertises only the features shown by `-device
MODEL,help` and README: one block queue (1024 entries, no multi-queue, no
SCSI), two net queues (256 entries, MAC only, no checksum/GSO/control
virtqueue), one RTC clock (read-only UTC, no alarms), one console port
and one guest-initiated vsock stream at a time (no datagram, seqpacket or
host-initiated connections). A connected `fd=` is single-use. A `path=`
listener accepts a fresh connection for each session, consistent with the
connection lifecycle in VirtIO 1.2 §5.10 and Linux
`net/vmw_vsock/virtio_transport_common.c`. The 9P export supports the 9P2000.L subset
in `hw/virtio/virtio-9p.c` (64 KiB `msize`, 16 walk elements, 1024 fids)
and regular files/directories/symlinks beneath the configured root;
writes require `readonly=off`. User-mode networking is IPv4 through
libslirp with explicit `hostfwd`; packet `fd=` requires a connected Unix
datagram/seqpacket socket. Checkpointing is blocked with VirtIO devices.

### PL011, 16550A and console

**AEMU:** [hw/char/pl011.c](../hw/char/pl011.c),
[hw/char/serial.c](../hw/char/serial.c) and
[hw/char/console.c](../hw/char/console.c).

**References:**

- Arm PrimeCell UART (PL011) TRM, ARM DDI 0183F r1p4
  ([Arm documentation](https://developer.arm.com/documentation/ddi0183/g/)),
  especially Table 3-1 (register summary/reset values), Table 3-12
  (UARTCR reserved bits) and Table 3-13 (UARTIFLS).
- Arm Base System Architecture DEN0094C 1.0C
  ([Arm documentation](https://developer.arm.com/documentation/den0094/c/)),
  B.2 Generic UART register frame, for base-aligned accesses and
  permitted widths.
- Linux 7.2.2 `drivers/tty/serial/amba-pl011.c` and the
  `Documentation/devicetree/bindings/serial/pl011.yaml` binding; QEMU
  `hw/char/pl011.c`.
- PC16550D UART datasheet; Linux 7.2.2 `drivers/tty/serial/8250/` and
  [serial-console documentation](https://www.kernel.org/doc/html/latest/admin-guide/serial-console.html);
  QEMU `hw/char/serial.c` and kvmtool `hw/serial.c`.
- Console mux behavior is AEMU-specific and documented in
  [README.md](../README.md#interactive-monitor); the serial Monitor escape
  and input buffering are covered by the serial test scripts.

**Checked:** PL011 register reset values, field masks, reserved-bit
read-zero behavior, base-address-aligned accesses, sub-word read-modify
write, FIFO enable changes and interrupt masks/clear; 16550A register
file, FIFO, line/modem status, interrupt identification, loopback,
FIFO timeout from the board clock and divisor, and reset modem-status lines; the console
mux's separation of host input from UART capacity.

**Limits:** PL011 is a register/FIFO/interrupt model: DMA, modem/flow
control, IrDA, error injection, baud timing, FIFO threshold/timeout
interrupt timing and full UARTFR status bits are not modeled. Early
console writes transmitted while `UARTEN` is clear are deliberately kept
to match QEMU's boot behavior. The 16550A model drains TX synchronously
and uses the divider only for the RX FIFO character timeout. The PC supplies
1.8432 MHz. RISC-V and LoongArch use the UART node's `clock-frequency`
(10 MHz and 100 MHz). Linux computes the divisor in `uart_get_divisor()`
in `drivers/tty/serial/serial_core.c`. The model has no
host modem-control backend, so the reset modem-status lines remain
asserted without delta changes. RX is delivered by the host backend.
Console mux code itself implements AEMU's Monitor interface, not an
external wire protocol. The PL011 regression is
[tests/functional/frontend/pl011.c](../tests/functional/frontend/pl011.c);
the 16550A regressions are in
[tests/functional/frontend/machine-devices.c](../tests/functional/frontend/machine-devices.c).

### x86 interrupt controllers, timer and RTC

**AEMU:** [hw/intc/apic.c](../hw/intc/apic.c),
[hw/intc/ioapic.c](../hw/intc/ioapic.c),
[hw/intc/i8259.c](../hw/intc/i8259.c),
[hw/timer/i8254.c](../hw/timer/i8254.c),
[hw/rtc/mc146818.c](../hw/rtc/mc146818.c),
[hw/rtc/rtc.c](../hw/rtc/rtc.c) and
[hw/i386/pc.c](../hw/i386/pc.c).

**References:**

- Intel 64 and IA-32 Architectures SDM, Volume 3, for the local APIC,
  interrupt delivery and MSR behavior.
- Intel 8259A Programmable Interrupt Controller datasheet (8259A PIC);
  Intel 82093AA I/O Advanced Programmable Interrupt Controller
  datasheet (24-pin I/O APIC); Intel 8254 Programmable Interval Timer
  datasheet.
- Motorola MC146818A Real-Time Clock Plus RAM datasheet; Linux 7.2.2
  `drivers/rtc/rtc-cmos.c` and
  [Linux RTC documentation](https://www.kernel.org/doc/html/latest/admin-guide/rtc.html).
- QEMU `hw/intc/{apic.c,ioapic.c,i8259.c}`, `hw/timer/i8254.c` and
  `hw/rtc/mc146818rtc.c`.

**Checked:** single-processor xAPIC priority arbitration, TPR/PPR/EOI,
fixed and lowest-priority delivery, physical/logical addressing, self-IPI
and local timer (including QEMU's `initial_count + 1` expiry period and
TDCR read/update behavior); 24-pin I/O APIC routing (IRQ0 override
mapping to GSI2 on PC, PCI INTx inputs 16–19); 8259
request/mask/priority/acknowledge; 8254 output waveforms and transition
scheduling for modes 0–5, preservation of the actual IRQ0 level on
restore, channel 2 speaker output and channel latch;
MC146818 calendar registers in BCD 24-hour UTC and its index register;
shared guest UTC clock.

**Limits:** x2APIC, NMI/SMI/INIT/SIPI, APIC physical-address relocation,
multi-processor routing and IOAPIC swizzling are not modeled. The RTC is
read-only for time fields: alarms, periodic/update interrupts and general
CMOS NVRAM are not modeled. The 8254 model covers the PC timer channels,
latch behavior and mode waveforms; read-back commands, BCD counting and
external gate edge behavior beyond the speaker gate are not modeled. See
[tests/functional/frontend/apic.c](../tests/functional/frontend/apic.c)
and [tests/functional/frontend/pit.c](../tests/functional/frontend/pit.c).
The [Linux boot matrix](../tests/functional/linux-boot/boot-matrix.py)
exercises the guest boot path.

### Arm GICv2/GICv2m and generic timer

**AEMU:** [hw/intc/arm-gicv2.c](../hw/intc/arm-gicv2.c),
[target/arm/target.c](../target/arm/target.c),
[target/arm/timer.h](../target/arm/timer.h) and
[hw/arm/virt.c](../hw/arm/virt.c).

**References:**

- Arm Generic Interrupt Controller Architecture Specification,
  version 2.0, ARM IHI 0048
  ([Arm documentation](https://developer.arm.com/documentation/ihi0048/latest/)).
- Arm Base System Architecture DEN0094C Appendix I, GICv2m
  Architecture ([Arm documentation](https://developer.arm.com/documentation/den0094/c/)).
- Arm Architecture Reference Manual for A-profile architecture, ARM
  DDI 0487, for the generic timer and PPI assignments; Arm PSCI DEN0022
  for the machine poweroff path.
- Linux 7.2.2 `Documentation/devicetree/bindings/interrupt-controller/arm,gic.yaml`,
  `drivers/irqchip/irq-gic*` and `drivers/clocksource/arm_arch_timer.c`.
- QEMU `hw/intc/arm_gic*.c`, `hw/intc/arm_gicv2m.c` and the Arm timer
  support in `target/arm`; kvmtool `arm64/gic.c` and `arm64/gicv2m.c`.

**Checked:** GICv2 distributor/CPU-interface registers used by Linux,
priority/preemption/priority mask, active and pending state, EOI,
SGIs/PPIs/SPIs including software set/clear pending, GICv2m
SETSPI_NS/type and MSI-as-edge semantics, reset, checkpoint restore and
architected timer PPI 27/30 wiring. The checkpoint saves PPI input levels,
SPI levels and software-pending state (`c3c6dbc` plus the timer update),
so asserted inputs and pending SPIs survive restore.

**Limits:** one CPU and a GICv2 model with 64 base inputs (or 128 when
the GICv2m frame is present: 64 base plus 64 MSI SPIs 64–127). GICv3/v4,
ITS, security states, virtual GIC interfaces and multi-CPU routing are
not implemented. The generic timer is a functional count/compare model,
not a cycle-accurate timer. Tests:
[tests/functional/frontend/gicv2m.c](../tests/functional/frontend/gicv2m.c).

### RISC-V PLIC, AIA and CLINT

**AEMU:** [hw/intc/riscv-plic.c](../hw/intc/riscv-plic.c),
[hw/intc/riscv-aplic.c](../hw/intc/riscv-aplic.c),
[hw/intc/riscv-imsic.c](../hw/intc/riscv-imsic.c),
[hw/intc/riscv-clint.c](../hw/intc/riscv-clint.c) and
[hw/riscv/spike.c](../hw/riscv/spike.c).

**References:**

- RISC-V PLIC specification 1.0.0
  ([repository](https://github.com/riscv/riscv-plic-spec)).
- RISC-V Advanced Interrupt Architecture 1.0
  ([repository](https://github.com/riscv/riscv-aia)), chapters for APLIC and IMSIC.
- RISC-V Privileged ISA specification and the SiFive CLINT/RISC-V ACLINT
  register layout for machine timer/software interrupts.
- Linux 7.2.2 DT bindings `sifive,plic-1.0.0.yaml`,
  `riscv,aplic.yaml`, `riscv,imsics.yaml`; drivers
  `drivers/irqchip/irq-sifive-plic.c`, `irq-riscv-aplic-*.c`,
  `irq-riscv-imsic-*.c`, `irq-riscv-intc.c` and
  `drivers/clocksource/timer-clint.c`; UAPI `arch/riscv/include/uapi/`.
- OpenSBI 1.3 and 1.8.1, QEMU `hw/intc/{sifive_plic.c,riscv_aplic.c,riscv_imsic.c,riscv_aclint.c}`
  and kvmtool `riscv/plic.c`.

**Checked:** PLIC priority/pending/enable/threshold/claim/complete for
one hart's M/S contexts; APLIC wired-to-MSI forwarding for single-hart
M/S domains, delegation, target/MSI address registers and level/edge
semantics; IMSIC `SETEIPNUM`/pending/enable/threshold/top external
interrupt; CLINT MSIP/MTIMECMP/MTIME and timer compare/wakeup; machine
and device-tree AIA wiring with OpenSBI 1.3/1.8.

**Limits:** one hart; PLIC has 32 sources and two contexts; APLIC models
the M/S domains with MSI delivery (no VS guest files or direct-delivery
guest mode); IMSIC has 255 usable IDs per file; CLINT is the single-hart
machine timer/software layout. Tests:
[tests/functional/frontend/aplic.c](../tests/functional/frontend/aplic.c)
and [tests/functional/frontend/check_riscv.py](../tests/functional/frontend/check_riscv.py).

### LoongArch PCH interrupt controllers

**AEMU:** [hw/intc/loongarch-pch.c](../hw/intc/loongarch-pch.c) and
[hw/loongarch/virt.c](../hw/loongarch/virt.c).

**References:**

- Loongson 7A1000 and 7A2000 bridge manuals and LoongArch processor
  manuals listed in the [LoongArch references](#loongarch64).
- Linux 7.2.2 device-tree bindings `loongson,pch-pic.yaml`,
  `loongson,pch-msi.yaml`, `loongson,eiointc.yaml` and
  `loongson,cpu-interrupt-controller.yaml`; drivers
  `drivers/irqchip/irq-loongson-pch-pic.c`, `irq-loongson-pch-msi.c`,
  `irq-loongson-eiointc.c`.
- QEMU `hw/intc/loongarch_pch_pic.c`, `loongarch_pch_msi.c` and
  `loongarch_extioi.c`.

**Checked:** PCH-PIC input mask/edge/polarity/route/vector registers,
HTMSI routing, PCH-MSI message injection, EIOINTC enable/node/ipmap/
coremap/ISR pending and W1C behavior, and device-tree wiring for
`loongson,pch-pic-1.0`, `loongson,pch-msi-1.0` and the
`loongson,ls2k2000-eiointc` compatible. Tests:
[tests/functional/frontend/loongarch-pch.c](../tests/functional/frontend/loongarch-pch.c)
and [tests/functional/frontend/check_target.py](../tests/functional/frontend/check_target.py).

**Limits:** single-core model with node 0/core 0 visible to EIOINTC; no
multi-core IPI routing or 7A2000-specific extensions beyond the modeled
7A-style PIC/MSI/EIOINTC path. PCI INTx uses PCH-PIC inputs 16–19 and MSI
uses vectors 64–255 through EIOINTC.

### Block backends (raw and QCOW2)

**AEMU:** [block/block.c](../block/block.c),
[block/raw.c](../block/raw.c), [block/qcow2.c](../block/qcow2.c) and
[block/README.md](../block/README.md).

**References:**

- QEMU QCOW2 format specification
  ([documentation](https://www.qemu.org/docs/master/interop/qcow2.html))
  and QEMU's `block/qcow2*` implementation as the format reference.
- QEMU `qemu-img` as an independent image creation, comparison and
  checking tool in [tests/functional/block/check.py](../tests/functional/block/check.py).
- Raw-image file semantics and host `flock`, memfd and Linux file I/O
  behavior described in [block/README.md](../block/README.md).

**Checked:** raw and QCOW2 v2/v3 headers, cluster/refcount/L1/L2
validation, allocation and zero clusters, extended L2 subclusters,
compressed clusters (DEFLATE and optional Zstandard), internal snapshots,
backing chains up to 32 files, eager refcount updates, dirty-bit flush
handling, locking, snapshot overlays and reported write/flush/close
errors; `qemu-img check`/`compare` consistency in the block test suite.

**Limits:** encrypted images, external data files, persistent bitmaps,
unknown incompatible features and images marked dirty/corrupt are
rejected. Embedded backing filenames are restricted to regular-file
basenames in the parent image's directory; absolute paths, directory
components, symlinks, special files and cycles are rejected. The format
and host-locking behavior are documented in [block/README.md](../block/README.md).

### Shared device runtime

The event loop, device lifecycle, DMA address space and timer interfaces
in [hw/core/device.c](../hw/core/device.c),
[hw/core/qdev.c](../hw/core/qdev.c),
[hw/core/machine.c](../hw/core/machine.c),
[hw/core/timer.c](../hw/core/timer.c),
[hw/core/dma.c](../hw/core/dma.c) and
[hw/core/event-loop.c](../hw/core/event-loop.c) are AEMU-specific. The
timer list is ordered by absolute machine-tick deadlines and embedded in
each `MachineState` (AEMU's single-threaded clock and event-loop context);
the `GuestTimer` storage belongs to its CPU, board or device owner. Its
rules are described in
[ARCHITECTURE.md](../ARCHITECTURE.md) and
[decision 3](decisions/0003-time-and-interrupts.md), and exercised by
[tests/functional/frontend/timer.c](../tests/functional/frontend/timer.c),
[tests/functional/pci/lifecycle.c](../tests/functional/pci/lifecycle.c)
and [tests/functional/pci/dma.c](../tests/functional/pci/dma.c).

## Regression tests from the review

| Test | Behavior | Reference |
| --- | --- | --- |
| [VirtIO MMIO](../tests/functional/frontend/virtio-blk.c) | Device configuration accepts aligned 1-, 2- and 4-byte accesses. Control registers require aligned 32-bit accesses. | VirtIO 1.2, Virtio Over MMIO |
| [PL011](../tests/functional/frontend/pl011.c) | Register accesses start at the register base. UARTCR resets to `0x0300` and UARTIFLS to `0x12`. Reserved UARTCR bits read as zero. | ARM DDI 0183F Tables 3-1 and 3-12, Arm BSA DEN0094C B.2 |
| [GICv2](../tests/functional/frontend/gicv2m.c) | Checkpoints preserve PPI and SPI input levels. | GICv2 level-sensitive interrupt state |

## Running the checks

Use `make -C <build-dir> -jN check-frontend check-devices` for host CPU,
device, PCI, VirtIO, NVMe, DMA and block tests. The guest kernel boot
checks and their configuration are in
[README.md](../README.md#reproduce-the-linux-and-coremark-checks),
[hw/nvme/README.md](../hw/nvme/README.md#tests) and
[hw/pci/README.md](../hw/pci/README.md#validation). Differential CPU
checks against a local QEMU checkout are described in
[the differential instruction tests](../README.md#differential-instruction-tests).
