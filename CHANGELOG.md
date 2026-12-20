# AEMU changelog

## [v0.3.0](docs/releases/v0.3.0.md)

AEMU now runs Linux programs and boots kernels on i386, x86-64, AArch64,
LoongArch64 and RISC-V64. See the [migration guide](docs/changes-since-v0.2.0.md)
before reusing build scripts, command lines or checkpoints from v0.2.0.

### Building and embedding

- Run `configure` once per build directory before `make`. One configuration
  covers all five targets and both modes. Use `make config` to inspect the
  toolchain and optional libraries. Changing `STAT` or `PLUGIN` rebuilds
  the objects that depend on that setting.
- Embed individual user and system cores through the [core API](README.md#embedding-an-execution-core).
  Observe instruction retirement, memory accesses and system calls through
  [instruction plugins](README.md#instruction-plugins). Rebuild plugins
  for the v4 callback layout. On AArch64, LoongArch and RISC-V, observe
  fetched words even when data reads of the code page are forbidden.
- Use `make -C build check-pci` to run host PCI and DMA tests against
  the same device objects linked into the system emulators.

### CPU models and execution

- Both x86 targets default to `Haswell`. Choose from eight Intel presets
  from Nocona through DiamondRapids or select an explicit ISA baseline.
  Linux reads the selected model's brand from the extended CPUID leaves.
  The generic x86-64-v3 and v4 presets require `+xsaveopt` for XSAVEOPT.
- AArch64 defaults to `neoverse-n2` in system mode and `max` in Linux-user.
  Select `max-v8` or `max-v9`, configure PAuth and BTI, or limit SVE and SME
  vector lengths. See the [CPU catalog](README.md#cpu-models-and-extensions).
- LoongArch defaults to `la664`. Select `-cpu la464` at runtime for LA464.
  Linux and native GCC can distinguish the two cores through their
  processor IDs. The virtual board reports the matching chip name.
- RISC-V defaults to `rva23u64`. Use `rv64gc` for the scalar baseline and
  `max` for optional extensions such as Zacas. In Linux-user mode the
  default profile counts instructions for `cycle`. Linux clocks and
  `rdtime` follow host time by default.
- Share CPU instance layout, instruction retirement and exception handling
  across targets. Cache one decoded instruction at a time. Speed up page
  lookups, x86 integer and SIMD execution and fixed-width AArch64 NEON
  operations.
- Enable `STAT=1` for a common exit report and per-privilege counters on
  all five targets. The Monitor still shows instruction and decode totals
  when detailed counters are disabled.

### Running Linux

- Run static ELF programs, static PIE and dynamically linked programs.
  Use `-L` to provide the guest loader and libraries. Share socket, wait,
  futex and event descriptor handling across guest ABIs, including i386.
  Linux-user runs a single process with one thread.
- Read complete directory entries from the writable part of a buffer.
  Resolve a dangling link under `-L` when the guest queries the link itself.
- Boot 32-bit and 64-bit x86 Linux bzImages directly. Extract kernels and
  matching initrds from trusted ext filesystems on raw or QCOW2 disks.
  Build a distribution kernel and module archive for each target.
- Extend board defaults with `--append-extra`. Inspect boot inputs and
  guest startup with `-d boot` and the [Monitor](README.md#interactive-monitor).
- Load ELF images without allocating a host page for every zero-filled
  BSS page. Reuse the same operation to clear accelerator memory.
- Inspect CPU models with `-cpu help`. Use the Monitor to inspect the
  memory map, devices, interrupt lines and timers. Enable `-d history`
  to check which of the last 16 attempted instructions retired.

### Devices and storage

- Add PCIe root buses with ECAM, 64-bit BARs, INTx, MSI, MSI-X, D3hot,
  function-level reset and direct DMA gated by each function's bus master
  setting. Keep unassigned large BARs out of the low address space.
- Share the board layout between firmware and device registration. Undo
  failed attachments, reset devices in phases and split busy VirtIO and
  NVMe queues across event loop iterations.
- Describe COM1 in the x86 ACPI tables. Linux's 8250 PnP driver can use
  IRQ 4 directly, avoiding the legacy probe that sends `0xff` on the console.
- Attach multiple VirtIO devices over MMIO and PCI, including console
  and vsock devices. Set the RTC epoch and forward IPv4 host ports.
  Clear stale receive frames on a network reset and handle disconnected
  sockets without terminating the emulator.
- Use VirtIO block or NVMe with raw and QCOW2 disks, including read-only
  and snapshot modes. Read DEFLATE and optional Zstandard-compressed
  clusters. Guest writes replace modified clusters with uncompressed data.
  Host write, flush or close errors now make an otherwise successful
  system emulator exit with status 1.
- Run functional AMD MI300X, Tenstorrent Wormhole, Arm Ethos-U65 and
  NVIDIA Blackwell compute workloads. Device help separates the vendor
  driver interfaces from AEMU's direct test protocols.

### CUDA and GB100

- Run native SM100 kernels on a Linux host CPU with
  [`aemu-cuda` or the host libraries](cuda/README.md). The optional
  [Stories42M test](cuda/README.md#run-stories42m-with-native-mxfp4)
  checks MXFP4 projections, incremental decoding and all 32,000 logits
  against a CPU reference.
- Run selected CUDA 12 and 13 shared-runtime programs with single-device
  virtual memory mappings, device graph launches and child grids.
  [Toolkit checks](cuda/README.md#validation) cover access faults, graph
  replay and both native and PTX-only fatbins.
- Use `-device gb100-pci` to exercise selected NVIDIA R580, R595 and R620
  [Linux driver paths](tests/functional/b200/nvidia/README.md). Guest
  workloads include llama.cpp, cuDNN and TensorRT inference.
- Keep kernel constraints consistent across immediate launches and CUDA
  graph capture. Rebind runtime registrations when the Driver context
  changes. Read linked CUBINs with the section table before or after data.
- Preserve the first channel fault and apply the same completion rules to
  empty and executing grids. Predicated-off transfers consume no queue slot.
- [Capture and replay one independent grid](cuda/README.md#capture-and-replay-one-grid)
  from the host adapter or a guest. Replay checks the execution outcome
  and writable memory without booting a guest.

### Compatibility

- The default RAM size is 4 GiB. A bare `-m` value now denotes MiB.
  Give each optional device a separate `-device` argument.
- Replace `-z` with [`-icount`](README.md#guest-time). Select a fixed number
  of nanoseconds per retired instruction and choose whether a halted
  machine waits for host time.
- Restore with `-restore DIRECTORY`. The only accepted format is `AEMUCP42`.
  Restore checks the board, CPU configuration, memory layout and device
  identities before loading RAM. An explicit `-cpu` must match the saved
  configuration. Restore can change the clock shift and sleep policy
  while preserving elapsed time. VirtIO devices, accelerators and PCIe
  functions prevent checkpointing.

## v0.2.0

The `v0.2.0` Git tag is the baseline for this changelog.
