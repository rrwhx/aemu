# Migrating from v0.2.0

Use this guide to update scripts written for the `v0.2.0` tag. For current syntax, run the target executable with `--help`.

## Configure before building

Run `./configure` at the source root or `../configure` inside `build/`.
Both commands configure all five architectures in both modes. Repeat
this step in each new build directory. To limit compilation, name the
products on the Make command line.

```sh
./configure
make -C build -j8 aemu-loongarch64 aemu-system-loongarch64 aemu_ref.so
```

Replace `TARGET_CPU=` with executable or library goals and `DIFF=1` with
`aemu_ref.so`. See [build settings](../README.md#configure-a-build-directory)
for compiler, plugin and statistics options.

## Update launch scripts

Start with the executable name and memory size. The same bare number now requests a different amount of RAM.

| At v0.2.0 | Current equivalent |
| --- | --- |
| `la_emu_user` and `la_emu_kernel` | `build/aemu-loongarch64` and `build/aemu-system-loongarch64` |
| `-m 16` requested 16 GiB | Use `-m 16G`. A bare `-m 16` now requests 16 MiB. |
| `--hda` for a disk | Use `-device virtio-blk-mmio,file=root.raw` for MMIO. For PCI, see [device options](../README.md#system-devices). |
| `make CLI=1` | The system emulator enables `-monitor stdio` by default. Press Ctrl+A then c to [switch to the Monitor](../README.md#interactive-monitor), or use `-monitor none` for serial only. |
| `CORE=la464`, `CORE=la664` | Select `-cpu la664` (default) or `-cpu la464` at runtime. Both models share one build. |
| `CORE=centaur320` | AEMU no longer offers Centaur320. Choose [`-cpu la464` or `-cpu la664`](../README.md#cpu-models-and-extensions) for a new LoongArch guest. |
| `-z` | Use an explicit [instruction clock](../README.md#guest-time), for example `-icount shift=3,sleep=off`. The old rate depended on the board. |
| `qckpt`, `--ckpt-mem` and `--ckpt-cpu` | Save with `ckpt NAME` and restore with `-restore DIRECTORY`. Current builds reject the older formats. |

Pass boot images to `-kernel` and saved checkpoint directories to
`-restore DIRECTORY`. If a script replaced `-append` just to add one option,
use `--append-extra` to keep the console and startup defaults. Everything
after a Linux `--` separator goes to PID 1, including any appended text.

For host PCI tests, run `make -C build check-pci` after configuration.
Make links the device objects with the configured optional libraries.
The [Python runner](../tests/functional/pci/check.py) supplies a temporary
NVMe disk and checks the test processes.

To inspect the original parser and monitor commands, run these commands from a checkout with the release tag.

```sh
git show v0.2.0:main.c
git show v0.2.0:debug_cli.c
```

## Review public API and plugin changes

These interfaces no longer accept the older forms:

- Rebuild plugins with the v4 callback table and export
  `aemu_plugin_install_v4`. The `fetched_word` callback lets SimPoint
  observe execute-only instructions before execution. Earlier plugin
  entry points and executable helper exports have been removed.
  Use `AemuPluginInfo::save_checkpoint` to save a system checkpoint.
  It returns zero on success or a negative errno.
- `AemuCoreResult` no longer has the `detail` field. Read exception
  metadata with `aemu_core_get_exception()`, and use
  `aemu_core_get_syscall()` for the syscall number, arguments and resume PC.
  Rebuild callers that read the old field.
- `difftest_init()` and `difftest_config_init()` are removed. Use
  `difftest_init_mode()` or `difftest_config_init_mode()` with an explicit
  `DiffMode`; `difftest_try_config_init_mode()` remains for handled errors.

## Check CPU settings when moving from a development build

The [release notes](releases/v0.3.0.md#default-cpus) list the defaults in
each execution mode. To reproduce an earlier run, set the CPU model and
extensions explicitly. Inspect the available names with `-cpu help`.

- Earlier development builds used the LA464 processor ID for `la664`.
  Resume checkpoints from those builds with the original binary.
  For the corrected LA664 identity, boot a fresh guest.
- On RISC-V, use `rv64gc` for a scalar guest. For software that needs vector
  instructions, check `rva23u64` against the binary's requirements. The
  development name `rv64gcv` has been removed.
- The x86 catalog no longer accepts `Westmere`, `Broadwell`, `Cascadelake-Server`,
  `Icelake-Server` or `SapphireRapids`. Choose a [supported Intel preset](../README.md#cpu-models-and-extensions)
  or an ISA baseline with the required extensions. The baseline names
  `i686` and `x86-64-v1` are available for i386 and x86-64 respectively.

## Understand changes that affect debugging

Check the following changes when reproducing an older test or trace.

- **Boot and ELF loading.** The five system targets share boot helpers. Boards choose the image format, addresses and default command line. [`-append`](../README.md#linux-boot-commands) replaces the default, so include the guest's console settings. Use `--append-extra` to extend either command line. In Linux user mode, the guest dynamic linker handles relocations. Check [the guest sysroot](../README.md#quick-start) before investigating an instruction fault in the loader.
- **Instruction retirement.** The loop commits the successor PC after execution. A branch can exhaust its instruction budget before the next fetch. A fault at the target then belongs to that fetch. See [instruction replay](decisions/0001-instruction-replay.md).
- **Translations.** Each CPU invalidates its software TLB when the effective translation context changes. A restored guest populates its cache again. RISC-V MPRV and subpage PMP checks explain why testing ordinary loads alone leaves gaps. See [translation state](decisions/0002-translation-state.md).
- **Checkpoints.** Use the system emulator for the saved architecture. [Restore](../README.md#checkpoints) reads the CPU configuration, RAM size, clock mode and guest UTC epoch from the checkpoint. Omit fresh boot options such as `-kernel` and `-initrd`. An optional `-cpu` checks the saved model and effective settings. The [checkpoint reader](../migration/checkpoint.c) accepts only `AEMUCP42`. Use the original binary for earlier formats. VirtIO devices, accelerators and PCIe endpoints prevent checkpointing.
- **Clocks and interrupts.** PC CMOS and VirtIO RTC use the same guest clock. In deterministic mode a fresh boot starts at 2025-01-01 UTC. A host console event can wake an idle CPU before the next timer deadline. See [guest time](decisions/0003-time-and-interrupts.md).
- **Memory above 4 GiB.** PC boards split RAM around the I/O window. All five PCI hosts can place 64-bit BARs above 4 GiB. The [i386 board](../hw/i386/pc.c) requests low placement first for kernels without PAE. Check the [PCI resource map](../README.md#pcie) when a guest lacks high-address support.
- **Upstream code.** The [QEMU manifest](../scripts/qemu-sources.json) records local checksums for the [SoftFloat header](../include/fpu/softfloat.h) and the [RISC-V floating-point helper](../target/riscv/interp/fpu_helper.c). The first uses unsigned shifts for FP32 and FP64 sign bits. The second keeps `mstatus.FS` clear when a Zfinx instruction sets a floating-point exception flag.

## Interpret counters and memory use

At `-icount shift=3`, one retired instruction advances guest time by 8 ns.
Adding `sleep=off` lets a halted machine advance to the next deadline
after checking for input. [Checkpoints](../README.md#checkpoints) store
elapsed nanoseconds and the clock options. Use the matching older binary
for a previous format.

When comparing Monitor output, count a delivered interrupt at CPU
acceptance. A masked line can change level many times without delivering
an interrupt. With `STAT=1`, all five targets report `interrupts=` for
deliveries and `soft-tlb` misses for accesses that needed a translation
or permission check in system mode. Older LoongArch and RISC-V builds
printed a separate exit summary even with statistics disabled. Use the
[common statistics](../README.md#embedding-an-execution-core) for scripts
that read these totals. LoongArch reports architectural
`tlb-refill-exceptions` separately. See [guest time and interrupt
delivery](decisions/0003-time-and-interrupts.md).

System ELF loading and accelerator memory clearing share the
[private anonymous memory helpers](../include/qemu/anon-memory.h).
They preserve bytes outside the requested range and discard complete
host pages where possible. Guest page size and accelerator translation
granularity can differ from the host page size. A large zero-filled BSS
can therefore occupy little resident memory until the guest writes it.

## Development builds and device state

- Development builds that exposed VirtIO balloon devices have no equivalent
  model in this release. Remove those options before starting a guest.
- A connected vsock `fd=` serves a single session. Duplicates of a socket
  share shutdown state and unread data. Use `path=` for reconnects.
- Restore older `AEMUCP41` files with their original executable. The
  [timer and interrupt records](decisions/0003-time-and-interrupts.md)
  changed together in `AEMUCP42`.

## Interpret accelerator results

Direct submissions, driver initialization and full applications test different interfaces. The links below give the reproduction steps and limitations for each path.

| Model | What the tests establish |
| --- | --- |
| AMD MI300X | [Direct Linux dispatch](../tests/functional/mi300x-linux/README.md) and [HIP through amdgpu, KFD and ROCr](../tests/functional/mi300x-linux/HIP.md) exercise the same gfx942 model. |
| Tenstorrent Wormhole | [TT-Metalium host examples](../tests/functional/tt-metal/README.md) use the simulator adapter. [Linux device kernels](../tests/functional/tt-kernel/README.md) exercise tt-kmd separately. |
| Arm Ethos-U65 | The [AArch64 Linux DRM test](../hw/accel/README.md#arm-ethos-u65-256) submits DMA and a two-channel convolution and checks their outputs. |
| NVIDIA B200 | [Direct instruction tests](../hw/accel/b200/README.md#validation) use AEMU command registers on all five targets. The host and NVIDIA driver paths below share the SM100a interpreter. |

### Choose a GB100 execution path

| What you want to check | Interface |
| --- | --- |
| A kernel launched directly by a guest | `-device b200-mmio` or `-device b200-pci` exposes the [AEMU test protocol](../hw/accel/b200/README.md#transport-and-launch). |
| A compiled kernel or supported CUDA calls on the Linux host | [`aemu-cuda` and the host libraries](../cuda/README.md) run on the host CPU. Select AEMU's libraries only for the process under test. |
| NVIDIA driver behavior inside Linux | `-device gb100-pci` exposes the [NVIDIA driver interface](../hw/accel/b200/README.md#nvidia-driver-interface). Use [matching guest modules, firmware and user-space libraries](../tests/functional/b200/nvidia/README.md#prepare-the-guest). |

Compare quantized runs with the same input and activation format. The
[Stories42M MXFP4 check](../cuda/README.md#run-stories42m-with-native-mxfp4)
quantizes both operands to MXFP4. The [llama.cpp MMQ check](../cuda/README.md#replay-one-quantized-projection)
uses Q8_1 activations. Those choices can change the next token. The
[prefill audit](../tests/functional/b200/nvidia/README.md#audit-one-request-in-isolation)
checks each backend's arithmetic and reports the first difference in
greedy token selection separately.

To isolate a failing launch, [record an independent grid](../cuda/README.md#capture-and-replay-one-grid)
and run `build/aemu-cuda --replay FILE`. Replay compares the recorded
outcome and writable bytes. A reproducible instruction fault counts as
a match. [Captures](../hw/accel/b200/README.md#single-grid-capture)
exclude driver and queue state and can contain prompts and weights.
Keep them private. A recording also stores the scheduler step count.
When changing scheduling or predicate handling, regenerate a recording
with the new build after checking the old and new outputs independently.

For a focused check of address calculations, the [`strides` kernel](../tests/functional/b200/kernels.ptx)
exercises the register-pair addend of `IMAD.HI` in a division sequence.
The [shared QMD workloads](../tests/functional/b200/qmd.h) check the
quotient and remainder without loading a model.
