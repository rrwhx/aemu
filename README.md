# AEMU

AEMU is a single-threaded interpreter for five CPU architectures on Linux.
Run individual Linux ELF programs in user mode or boot a kernel in system
mode. The system emulators share devices, storage, networking and
accelerator models written in C.

[Build](#build) · [Linux boot commands](#linux-boot-commands) ·
[CPU models](#cpu-models-and-extensions) · [Devices](#system-devices) ·
[Host CUDA](cuda/README.md) · [Monitor](#interactive-monitor) · [Checkpoints](#checkpoints) ·
[Tests](#reproduce-the-linux-and-coremark-checks) · [Architecture](ARCHITECTURE.md) ·
[Reference sources](docs/reference-sources.md) ·
[Project direction](ROADMAP.md) · [v0.3.0 release notes](docs/releases/v0.3.0.md) · [Changelog](CHANGELOG.md) ·
[Migration from v0.2.0](docs/changes-since-v0.2.0.md) · [Licensing](LICENSE)

## Quick start

From the source root, [install the build dependencies](#build), then
configure and build in a separate directory.

```sh
mkdir -p build
cd build
../configure
make -j8
cd ..
```

Every configuration includes all five guests and both execution modes.
For a single executable, run `make -C build -j8 aemu-system-x86_64`.
The following examples run from the source root.

| Architecture | User-mode executable | System-mode executable | Linux boot input |
| --- | --- | --- | --- |
| `loongarch64` | `build/aemu-loongarch64` | `build/aemu-system-loongarch64` | LoongArch ELF64 `vmlinux` |
| `i386` | `build/aemu-i386` | `build/aemu-system-i386` | 32-bit `bzImage` or ELF32 `vmlinux` with a physical startup entry |
| `x86_64` | `build/aemu-x86_64` | `build/aemu-system-x86_64` | 64-bit `bzImage` or ELF64 `vmlinux` with a physical `startup_64` entry |
| `aarch64` | `build/aemu-aarch64` | `build/aemu-system-aarch64` | uncompressed little-endian `arch/arm64/boot/Image` with 4, 16 or 64 KiB pages |
| `riscv64` | `build/aemu-riscv64` | `build/aemu-system-riscv64` | OpenSBI `fw_dynamic.bin` and uncompressed `arch/riscv/boot/Image`, or OpenSBI `fw_payload.elf` |

```sh
build/aemu-x86_64 ./guest-program arg1
build/aemu-system-x86_64 -m 256M -kernel /path/to/vmlinux -initrd /path/to/initrd.cpio
```

`make` builds all ten emulators and their core libraries. Use
`make emulators` or `make libraries` for just one group. You can also
name individual binaries or objects, including files under `obj/<arch>/`
and `obj/common/` in the build directory. Give all requested targets
to one `make -jN` invocation to share compilation work.

To run a dynamically linked program, use `-L DIR` with a guest sysroot
containing its ELF interpreter and shared libraries. This example uses the
Debian RISC-V cross toolchain and its runtime directory.

```sh
riscv64-linux-gnu-gcc -o hello-rv64 hello.c
build/aemu-riscv64 -L /usr/riscv64-linux-gnu ./hello-rv64
```

AEMU starts the interpreter named by `PT_INTERP` for both PIE and fixed-address
executables. The guest interpreter relocates the program, searches for shared
libraries and handles `dlopen()`. Absolute guest paths use the copy under
`-L DIR` when it exists and fall back to the host path otherwise. Relative
paths use the current working directory or the guest syscall's directory
descriptor. You can omit `-L` when the host already has the guest runtime at
the expected paths. The executable argument itself is a host path.

## Build

Use GNU Make 4.2 or later, a GNU C11 compiler and Python 3.9 or later. The Linux-user
executables use the host C and math libraries. The CPU
interpreters, decoder tables and SoftFloat sources are included in AEMU.
Python 3 generates the AArch64, LoongArch64 and RISC-V decoders at build time.
The AArch64, LoongArch and RISC-V system targets also use `dtc`, `xxd`
and libfdt. On Ubuntu install `build-essential python3 pkg-config
zlib1g-dev device-tree-compiler xxd libfdt-dev`. The default emulator
build needs no C++ toolchain or runtime. The optional example plugins use C++.
The accelerators require no host GPU, vendor driver, firmware download
or vendor simulator library. The shared SM100 engine can
[capture and replay a CUDA grid](cuda/README.md#capture-and-replay-one-grid)
and run [Stories42M with native MXFP4](cuda/README.md#run-stories42m-with-native-mxfp4).
Building the optional model sample requires CUDA and CUTLASS.
System mode links zlib (`zlib1g-dev` on Ubuntu) for DEFLATE-compressed
QCOW2 clusters. Configure detects `libzstd` (`libzstd-dev` on Ubuntu) for
Zstandard-compressed QCOW2 clusters and CUDA fatbins. Use `--enable-zstd`
to require it or `--disable-zstd` to omit it. The Linux storage tests also use
`qemu-utils` and `e2fsprogs` on the host.
For user-mode networking on Ubuntu, install `libslirp-dev libglib2.0-dev`
before running `./configure --enable-slirp`. Check both dependencies with
`pkg-config --cflags --libs 'slirp >= 4.1'`. Ubuntu 26.04 packages the GLib
development metadata separately from `libslirp-dev`.

Use a guest toolchain to build test ELFs and QEMU to compare their results.

### Configure a build directory

Run `configure` once per build directory before running `make`.
The [quick start](#quick-start) uses `../configure` from `build/`.
Running `./configure` at the source root selects the same directory.
Both `make` at the root and `make -C build` use that configuration.
Outside the checkout, run the script by absolute path from an empty
directory.

Use a separate directory for each build profile. For example, this
profile uses Clang, debug flags and execution statistics.

```sh
./configure --build-dir=build/dev --cc=clang --enable-debug --enable-stat \
    --disable-slirp
make -C build/dev -j8
make -C build/dev config
make -C build/dev -j8 STAT=0 aemu-riscv64
```

`make -C DIR` and `make BUILD_DIR=DIR` use the same build rules. A Make
command-line assignment overrides a saved setting for that invocation.
Run `./configure --help` for all options and `make help` for build goals.

| Setting | Configure options | Make overrides |
| --- | --- | --- |
| Debug and optimization | `--enable-debug`, `--optimization=2`, `--disable-lto` | `DEBUG=1 OPT_LEVEL=2 LTO=0` |
| Host tuning and statistics | `--enable-native --enable-stat` | `NATIVE=1 STAT=1` |
| Plugins | `--enable-plugins` | `PLUGIN=1` |
| Optional libraries | `--enable-slirp`, `--disable-zstd` | `SLIRP=1 ZSTD=0` |

Configure checks the compiler, linker, Python, device tree tools, libfdt
and zlib. It detects Slirp and Zstd through `pkg-config`. Explicitly
enabling a missing library is an error. Configure checks the C++ toolchain
when plugins are enabled.

Each build directory holds a forwarding `Makefile`, settings and probe
results in `config-host.mak`, the original configuration in `config.status`
and diagnostics in `config.log`. Run `make config` to inspect the current
settings, including which features were detected automatically, or
`make doctor` to check the tools and libraries. Run `./config.status`
inside the build directory to repeat the checks after installing a
dependency. Make runs it automatically when the configuration scripts
change. To change options, run `configure` again with the desired options.
A failed check leaves the previous configuration usable.

`make clean` removes build products and keeps the configuration.
`make clean-x86_64` removes only x86-64 products. `make distclean`
also removes the generated configuration files. Reconfiguring a
directory preserves its existing images and build products.

### Compiler flags and incremental builds

Host C compilation defaults to `-g -O3 -std=gnu11 -Wall -Werror` and
adds `-flto=auto` when the compiler and linker support it. Debug builds
use `-Og` and disable automatic LTO. Set `CC`, `CFLAGS` and `LDFLAGS`
when running `configure` to override defaults. For a local build,
`--enable-native` selects supported host tuning flags and disables
implicit floating-point contraction. This tunes the host interpreter
and leaves the guest ISA unchanged. Keep the default for binaries
distributed to other CPUs.

`configs/targets/<guest>.mak` selects the CPU sources, board and generated
headers. All five targets use the [interpreter build rules](accel/interp/Makefile.inc).
The two x86 targets share their [instruction and board sources](target/i386/Makefile.inc).
A single Make dependency graph builds objects under
`$(BUILD_DIR)/obj/<guest>/`, with separate directories for user mode, system mode
and difftest. Host-only objects live under `$(BUILD_DIR)/obj/common/`. The
objects shared with difftest use PIC. Difftest compiles the execution loop
and statistics with its own mode flags.
Changing the compiler or compile flags rebuilds the affected objects. Changes
limited to link flags relink the binaries. All targets support `PLUGIN`.

[Configure](configure) owns the option defaults. The [host header](include/config-host.h)
describes the Linux and compiler interfaces used by QEMU-derived code.
Make writes separate statistics and plugin headers in `obj/common/config/`.
Compiler dependencies select which objects to rebuild after `STAT` or
`PLUGIN` changes. For example, enabling statistics must rebuild all users
of the SM100 profiling fields. It leaves the shared ELF reader untouched.
The reference library excludes external instruction plugins.

A single LoongArch build supports both `la664` (default) and `la464`.
Select the model with `-cpu` at launch or set `DiffConfig.cpu_option`
before initializing a reference machine.

```sh
./configure
make -C build -j8 aemu-loongarch64 aemu-system-loongarch64 aemu_ref.so
build/aemu-loongarch64 -cpu la464 ./program
```

The reference library is `$(BUILD_DIR)/aemu_ref.so`.
The reference library supports CPU-only difftest and COSIM with devices and
instruction-driven timers. Select the mode at initialization with
`difftest_init_mode` or `difftest_config_init_mode` from `include/exec/difftest.h`.
Use `difftest_try_config_init_mode` to handle initialization errors in the caller.
On failure it returns false and retains the current reference machine.
Call `difftest_destroy` to release the reference machine.

## Embedding an execution core

`make libraries` builds `$(BUILD_DIR)/libaemu-user-<arch>.so` and
`$(BUILD_DIR)/libaemu-system-<arch>.so` for each guest architecture. Each
library uses the same interpreter objects as its executable and exposes the
C interface in `include/aemu/core.h`. Use `aemu_core_mode` to query the mode.

Create an `AemuCore` with flat RAM at guest address zero, load instructions
and data with `aemu_core_write_ram`, and set the PC with
`aemu_core_write_reg`. `aemu_core_run` executes an instruction budget and
reports the instruction count, PC and stop reason to the caller. Each handle
owns its registers, RAM and instruction clock. Call `aemu_core_destroy` to
release it.

`aemu_core_create(size)` selects the default CPU. To use the CLI model and
feature syntax, call `aemu_core_create_with_cpu(size, "max,vlen=256", error,
sizeof(error))` in a RISC-V library, for example. On failure the function
returns `NULL` and fills the optional error buffer. The caller can retry
without restarting its process. `aemu_core_reset(core)` resets CPU state,
timers and execution counters using the original configuration. It preserves
RAM and leaves the original core intact on failure.

The core library and the monitor use the same target register descriptions.
To inspect the current CPU, call `aemu_core_reg_info` with a register group
and successive indices starting at zero. Stop on `false`. The returned name,
size in bytes and write permission describe one register. The groups are
`AEMU_REG_GPR` (including PC), `AEMU_REG_FP`, `AEMU_REG_VECTOR` and
`AEMU_REG_CONTROL`. Available aliases and vector lengths depend on the
CPU and its current mode.

`aemu_core_read_register` and `aemu_core_write_register` take a name and a
buffer of exactly the reported size, least significant byte first. These
transfer raw bits. The x87 registers `st0` through `st7` hold 80-bit
values and follow the current stack top. A write marks the destination slot
valid. Writing a narrower vector view preserves the other bits. Control registers are
read-only snapshots. The numbered GPR and PC functions remain available.
A PC write also releases a halted core.

The user core yields `AEMU_CORE_SYSCALL` at a Linux system call.
`aemu_core_get_syscall` reads the ABI, number, six arguments and resume PC for
that stop. An x86-64 core reports `AEMU_CORE_SYSCALL_I386` for `int $0x80`.
Write the return value to the guest return register before resuming execution.

Use `aemu_core_get_exception` after a fault or exception stop. It reports the
instruction PC, the current PC at the stop, and the source of the code.
When an address is available, its address space distinguishes guest virtual
memory, guest physical memory and x86 I/O ports.

`make STAT=1` builds all five architectures with execution statistics.
On normal guest exit or poweroff, each emulator writes an `aemu-stat:` line
to stderr with completed interpreter instructions, host elapsed seconds
and instructions per host second. The accompanying `aemu-decode:` line counts
completed dispatches for which an existing entry executed (`hits`), successful
decodes that installed an entry (`fills`), and ordinary interpretation without
a fill (`fallback`). A handler that exits through a nonlocal trap does not
increment these counters. With statistics disabled, the CLI omits the
exit report on all targets. The Monitor still provides `info stats` for
instruction and decode totals.

With `STAT=1`, `info stats` and the exit report also show instruction-page
cache hits and misses, logical load/store attempts, cross-page transfers,
system call entries, delivered interrupts and exceptions. System mode
groups instruction and memory counters by guest privilege. Retirement
uses the privilege at instruction entry, even for a return from exception.
LoongArch and RISC-V also count selected instruction families. A split access counts once even if
it requires several MMIO transactions. System mode counts each MMIO
transaction separately. The software TLB counters include fetches that
miss the instruction-page cache. Flush counts distinguish context changes
from explicit invalidation, with generation wraps counted separately.
Linux-user reports the data-page cache instead. These counters belong to
the current emulator instance and start fresh on checkpoint restore.

## Instruction plugins

Build the five Linux-user and five system emulators with `PLUGIN=1` to enable
`-plugin FILE[,ARG]` (also `-p`). Each invocation loads one shared library.
For example, the following commands record the first 20 instructions of a
RISC-V executable, including register operands and data memory accesses.

```sh
./configure --build-dir=build/plugins-on --enable-plugins
make -C build/plugins-on -j8
printf 'si 20\nquit\n' | build/plugins-on/aemu-riscv64 -monitor stdio \
    -plugin build/plugins-on/plugins/libtrace.so,trace.log ./guest-riscv64
python3 tests/functional/frontend/check.py --build-dir build/plugins-on --plugins
```

`make plugins` builds the shared libraries alone in `$(BUILD_DIR)/plugins/`.
The build accepts local `plugins/*.cc` sources, `DEBUG`, `CXXFLAGS` and
`LDFLAGS`. Run `make clean-plugins` to remove the plugin build products.

Implement `aemu_plugin_install_v4` from [aemu-plugin.h](include/plugins/aemu-plugin.h).
Check `info->abi`, register the callbacks you need, and return zero. The
architecture, mode, word size, register names and read helpers are available
through `AemuPluginInfo`. A virtual debug read avoids MMIO. A physical RAM
read requires a system machine. `info->save_checkpoint` saves a system-mode
checkpoint and returns zero or a negative errno. Callback data is valid
during the call. The interpreter collects only subscribed events. Use the
function pointers in `AemuPluginInfo` for access to the emulator.

- `begin` reports the PC before fetch. `end` reports the same PC, the next
  PC, the instruction bytes in guest order, their length and the outcome.
  A fault can leave a partial instruction or no bytes. A handled trap
  reports the handler PC. Only normal completion counts as retirement.
- `fetched_word` reports the PC, instruction word and byte length after a
  successful fetch and before execution on AArch64, LoongArch and RISC-V.
  This includes execute-only pages. On x86, decoding and execution can
  fetch bytes incrementally. Use `end` for the captured bytes there.
- `gpr` reports the whole architectural register before a read and after
  a write. Its width is four bytes on i386 and eight on the other targets.
  The bit offset is always zero. An x86 high-byte write reports the merged
  register. AArch64 W writes report a zero-extended result, and RISC-V
  and LoongArch word arithmetic reports the sign-extended result.
  Discarded zero-register writes have no event. The stream covers integer
  operand helpers. Implicit state, flags and vector registers can be absent.
- `memory` reports completed data accesses. A split transfer through the
  common memory path produces one event after completion. Instruction
  fetch, DMA, debug reads and Linux syscall buffer copies are separate.
- `atomic` reports the guest virtual address, byte width, operation and
  outcome once per completed read-modify-write, compare-exchange, load
  reservation or conditional store. Host retries are invisible. A failed
  comparison or lost reservation reports `success=false`. A memory fault
  before the operation completes produces a trap without an atomic outcome.
  Memory events describe actual accesses separately. For example, a failed
  x86 locked compare-exchange can write back the original value.
- Linux-user `syscall` reports the guest number and six raw arguments.
  `syscall_ret` reports an ordinary return, including negative errors.
  Exit, signal return and other transfers without a normal return have
  no return event. The instruction outcome remains independent.
- `stop` releases plugin state when the frontend finishes.

A trace line such as `atomic sc 402000 4 failed` records a failed four-byte
conditional store at guest address `0x402000`. Fetch exceptions may report
only the bytes already available. Tracing never retries the fetch.

The portable examples are `libtrace.so`, `liblog_exec.so`,
`liblog_exec_reg.so`, `liblog_exec_load_store.so` and `libhot_pc.so`.
The first four accept an optional output path and default to stdout.
Pass `log_file=PATH` to `libhot_pc.so`. The LoongArch profiling examples
are `libbblk.so`, `libbbv.so`, `libbbv_naive.so`, `libsimpoint.so`,
`libhot_func.so` and `libhot_func_two_level.so`.

## Interactive monitor

The system emulator enables the stdio monitor by default.

```sh
build/aemu-system-loongarch64 -m 1G -kernel vmlinux
```

The system emulator starts with input directed to the guest serial console.
Press Ctrl+A followed by c to pause and enter the monitor. Press the same
sequence again or enter `cont` to return to the serial console and resume.
Ctrl+C goes to the guest in serial mode and cancels the current input line
in the monitor. Ctrl+A is a silent shortcut prefix. In serial mode, press
Ctrl+A twice to send one literal Ctrl+A to the guest. Ctrl+A followed by h
displays the shortcuts. In the monitor it also redraws the current input line.
Ctrl+A followed by x exits AEMU from the serial console or monitor.
Use `-monitor none` to pass all terminal input to the guest serial console.

Use `help`, `help info` or `info help` at the prompt. Use `si [count]`,
`break addr` and `delete [breakpoint]` for execution control. The command
`x /4xw addr` reads virtual memory and `xp /4xw addr` reads physical RAM.

| Monitor command | What it shows |
| --- | --- |
| `info status`, `info registers`, `info fpr` | Resume PC, retired instructions, integer and floating-point registers |
| `info registers NAME` | One register, including a complete vector. GPR aliases such as RISC-V `a0` work. |
| `info vector` | Active vector register views, including aliases and predicate or mask registers where supported |
| `set $NAME = 0xVALUE` | Write a GPR, PC, floating-point or vector register. Short values are zero-extended. |
| `info cpu` or `info cpus` | CPU identity, privilege level and active extensions. Linux-user also shows the ELF hardware capability masks. |
| `info stats` | Instructions retired in this session, MIPS outside monitor pauses, decode hits, fills and uncached executions |
| `info history` | With `-d history`, the last 16 attempted PCs and whether each retired. Byte previews use the current address mappings. |
| `info csr` | Mode-specific control registers |
| `info tlb` | System translation state. LoongArch also has `info lsx`. |
| `info boot` | Machine, CPU, RAM, clock and boot inputs or the checkpoint path |
| `info block` | Configured disks, image paths, format selection, read-only, snapshot and backing options |
| `info network` | Configured network backends, descriptors, host loopback and forwarding rules |
| `info mtree` or `info mtree -f` | Physical RAM, reserved RAM, ROM, MMIO ranges and the separate I/O port space |
| `info qtree`, `info qtree -b` | Devices, transports, UART and VirtIO IRQ connections, and console binding. The brief form omits wiring and windows. |
| `info pci` | PCI bus, device IDs, active BAR addresses, bus mastering and interrupt mode |
| `info irq` | Source, controller input, current level and rising edges per wire, followed by CPU interrupt state |
| `info timers` | Guest clock, RTC time in UTC nanoseconds and each source's active and idle deadlines in guest ticks |

For example, use `set $xmm0 = 0x1234` and `info registers xmm0` on x86.
The same low bits are visible in `ymm0` on an AVX CPU. A register write
affects the paused guest as soon as it succeeds.

The device and timer commands apply to system emulation. One device can
own several address windows. Register reads through the monitor never
acknowledge an interrupt. IRQ counters and instruction history are local
to the running emulator process. After `-restore`, `info cpu` identifies
the preset as `restored` and shows the effective CPU state.

Use `ckpt NAME` in system mode to save RAM, CPU and board state in
`NAME_icount_N/checkpoint.bin`, where `N` is the retired instruction count.
User-mode executables start at the monitor prompt with `-monitor stdio`.
After `cont`, Ctrl+C or a breakpoint returns to the user-mode monitor.

## Guest time

The default machine clock follows host monotonic time while the CPU runs.
The Monitor pauses guest time. To drive the clock from retired instructions,
pass `-icount [shift=]N[,sleep=on|off]`. Both system and Linux-user
emulation support integer shifts from 0 to 10. Each retired instruction
advances virtual time by `2^N` nanoseconds, independent of the board.

| Arguments | Running CPU | Halted system CPU |
| --- | --- | --- |
| `-icount 0` | 1 ns per instruction | Wait in real time |
| `-icount shift=3` | 8 ns per instruction | Wait in real time |
| `-icount shift=2,sleep=off` | 4 ns per instruction | Advance to the next timer after checking ready input |

`sleep=on` is the default. With `sleep=off` and no timer armed, the
machine waits for external input with virtual time stopped. Idle waits
never increment the retired instruction count. Linux-user accepts the
same syntax but has no board idle loop. AEMU implements fixed shifts only.
Adaptive timing, host alignment and QEMU record/replay options are unsupported.

Each hardware counter keeps its advertised frequency. For example, the
1 MHz Arm counter advances once per 125 instructions at `shift=3` during
uninterrupted execution. A timer fires on the first instruction boundary
at or after its deadline. The virtual execution rate controls guest time.
It does not predict physical CPU performance. See `info timers` for the
active clock and pending deadlines.

## Checkpoints

Restore with the system emulator for the checkpoint's architecture.

```sh
build/aemu-system-loongarch64 -restore NAME_icount_N
```

AEMU restores the original CPU model, effective extensions and CPU
properties. Omit `-cpu` to use the saved settings. An explicit `-cpu`
checks the model and effective configuration. For example, a checkpoint
saved with `-cpu Haswell,-aes` also accepts `-cpu Haswell,aes=off`.
It rejects plain `Haswell` and other v3 processors. The Monitor's
`info cpu` command shows the original model after restore.

An explicit `-m` must match the saved RAM size. Omitted clock fields retain
their saved values. You can change `shift` or `sleep` while keeping the
same CPU capabilities. The new rate applies to instructions executed after
restore, preserving elapsed time and outstanding timer deadlines.

```sh
build/aemu-system-loongarch64 -restore NAME_icount_N -icount shift=2
build/aemu-system-loongarch64 -restore NAME_icount_N -icount sleep=off
```

The second command requires an instruction-clock checkpoint. Switching
from host time to instruction time requires a shift and defaults to
`sleep=on`. RISC-V rejects that switch if it changes Zkt or Zvkt exposure.
Press Ctrl+A followed by c to inspect or save the restored guest. Options
such as `-kernel`, `-append`, `--append-extra`, `-initrd`, `-bios` and `-w`
apply to a fresh boot. All five targets use the `AEMUCP42` format. Older checkpoints are
rejected. Restore checks the architecture, board, effective CPU settings,
memory layout and device directory before reading RAM.

Use the original emulator for `AEMUCP41` checkpoints. The new device
records preserve the PIT output level, the remaining 16550 FIFO timeout,
and GICv2 input levels and software-pending interrupts.

Checkpoints restore serial registers and buffered input, interrupt controllers,
timers and the RTC's UTC starting point. On x86 the selected CMOS register
is also restored. Time spent away from the guest does not advance its RTC.
Device sections are matched by type and primary I/O resource. Restore checks
the complete stream before the bus calls each device's `post_load` hook to
reassert IRQs. The machine then recomputes timer deadlines. The
guest starts with empty translation caches.
Checkpoint save and restore require a machine without VirtIO devices, accelerators or PCIe endpoints.

RAM, reserved RAM and ROM have distinct physical memory descriptors. CPU
reads and instruction fetches can access ROM, while guest stores and device
DMA require writable memory. Checkpoints include the contents of backed
regions.
The RISC-V OpenSBI image supplied with `-bios` runs from writable RAM.

The machine has one UTC clock for both the PC CMOS RTC and the optional
VirtIO RTC. At fresh boot it starts at host UTC, or at 2025-01-01 00:00:00 UTC
with `-icount` for reproducible runs. To set the calendar independently,
pass `-rtc base=utc` for host UTC at startup or a UTC date such as
`-rtc base=2024-02-29T08:30:00`. A date alone means midnight. The clock
accepts nonnegative Unix timestamps representable in 64-bit nanoseconds.
A restore uses the checkpoint's RTC epoch and rejects `-rtc`.
Both devices advance with guest virtual time and pause at the Monitor
prompt. Later changes to the host wall clock
do not affect them.

On i386 and x86-64 the built-in MC146818-compatible RTC uses ports 0x70 and
0x71. It reports a read-only 24-hour BCD calendar, including weekday and
the century byte at index 0x32. Time writes, alarms and periodic interrupts
are unsupported.

## Machine and device model

The board defines the RAM layout, device windows and IRQ wiring. Fresh boots
load the image into that layout before opening device backends. Checkpoint
restore assembles the board before loading saved state.
The machine owns its CPU, physical address space and devices. CPU translation
resolves virtual addresses, and VirtIO DMA maps guest physical memory directly.
A flat core keeps its machine and RAM in place during CPU reset. CPU-owned
timers are declared in `InterpTarget.timer`. The CPU lifecycle code registers
the timer when attaching a CPU and removes it on release. Differential
references omit CPU timers. RISC-V S/VS timer comparators and
LoongArch's countdown timer run even in a flat system core. AArch64
timer status is readable without a GIC. The board connects the physical
and virtual timer outputs to the GIC. CLINT and PIT remain board devices.
Reference initialization builds the replacement machine at its final address
before releasing the previous instance.

All five system targets use one 2,048-entry direct-mapped software TLB per CPU.
Reads, writes and instruction fetches share a slot indexed by the 4 KiB virtual
page number, including 4 KiB slices of guest large pages. Each slot records the
physical page, an optional host pointer and permissions checked by the target
MMU. A change of effective context or an explicit TLB flush advances a 32-bit
generation and invalidates the current instruction page. Counter wrap clears
the table. On RISC-V, MPRV can select a different context for a data access
and the next instruction fetch.
Pages with subpage PMP protection are checked on each access.

Devices declare valid I/O sizes, alignment and optional access checks.
The board selects MMIO fetch and unassigned access behavior. An unassigned
data read returns all ones on the PC and zero with a diagnostic on the
LoongArch board. Arm and RISC-V raise CPU access exceptions. Split transfers
check both translations and all device fragments before issuing transactions
in address order.

A device owns its state and can expose several I/O regions. A single device
registration transfers ownership to the bus. Its `fini` hook runs once, on
registration failure or at teardown. A failed `io_register_devices` call
rolls back all windows and leaves ownership with the caller. If a later
platform device fails to attach, the machine removes the devices and
timers added during that attachment pass. The board connects the
registered UART directly to the console. The 16550 uses the same creation
path for the PC's I/O ports and the other boards' MMIO windows.

VirtIO backends initialize a `VirtioDevice` with their operations, features and
configuration. The MMIO and PCI transports supply queue storage, DMA mappings
and notification delivery. Both use the same feature negotiation, split-ring
engine and request handlers. A successful registration supplies the
device's name to both the monitor and the IRQ line. Initialization and guest
status resets use the same queue reset path. A busy VirtIO queue processes
up to eight requests per slice. NVMe processes up to four work items.
Remaining work runs through the event loop. A single synchronous backend
operation can still block the emulator.

The board connects each UART, VirtIO transport and accelerator after registration,
using the IRQ number on its primary resource. The PC enables the 16550
OUT2 gate for COM1. On a fresh boot, the bus first quiesces sources and
then resets device state, both in reverse registration order. It rebuilds
outputs in registration order. A device reset preserves host resources,
wiring, CPU state and RAM. Restore uses `post_load` in registration order.
Both paths then update timer outputs and schedule the next event.

Embedded `GuestTimer` objects register with the owning machine, carry
absolute machine-tick deadlines in a sorted active list, and drive IRQ
endpoints when due. The interrupt controller handles arbitration, and the
CPU architecture decides whether a request wakes the CPU or enters an
exception handler.

## Source layout

| Directory | Contents |
| --- | --- |
| `target/{arm,i386,loongarch,riscv}/` | CPU state, ISA definitions and architecture-specific `interp/` instruction handlers |
| `accel/interp/`, `include/exec/` | Interpreter runtime and shared execution interfaces |
| `cuda/` | Optional host SM100 launcher, CUDA Driver API and Linux x86-64 runtime adapter |
| `hw/core/`, `include/hw/core/` | [Machine](hw/core/machine.c), [timers](hw/core/timer.c), [address space](hw/core/address-space.c), [I/O](hw/core/ioport.c), [device lifecycle](hw/core/qdev.c) and [event loop](hw/core/event-loop.c) |
| `hw/`, `block/` | Boards, buses, device models and shared raw and QCOW2 block backends |
| `system/`, `linux-user/` | System boot and ELF loading, Linux process setup, guest memory access and syscall handling |
| `fpu/`, `util/` | SoftFloat, the common command-line entry point and host utilities |
| `monitor/`, `migration/` | Interactive monitor and checkpoints |
| `configs/targets/`, `contrib/plugins/` | Target build definitions and example plugins |
| [Device sources](hw/Makefile.inc), [accelerators](hw/accel/Makefile.inc), [tests](tests/Makefile.inc) | Shared host objects for emulators, CUDA and device tests |
| `scripts/` | Helper scripts and linker scripts; see [scripts](scripts/README.md) |
| `tests/tcg/`, `tests/functional/`, `tests/bench/` | ISA comparisons, Linux boot checks and guest benchmarks |

Each CPU family has its interpreter entry point in
`target/<family>/interp/interpreter.c`. Instruction handlers live in separate
`.c` files by domain. The build includes `.c.inc` fragments for generated
decoders, macro tables and SoftFloat internals. CPU helpers use QEMU's
`*_helper.c` naming. Architecture-specific Linux user support lives under
`linux-user/<family>/`.

C functions and variables use `snake_case`, and named types use `CamelCase`.
Shared interpreter interfaces use the `interp_` prefix. Use `cpu` or `cs` for
`CPUState`, `env` for `CPUArchState`, and `ctx` for a decoding or execution
context. Each target's `ArchCPU` embeds the common parent followed by the
register environment. See [CPU selection and state](ARCHITECTURE.md#cpu-selection-and-state).

Instruction handlers use `include/exec/insn-ops.h` for common arithmetic.
Read live register values at execution time, including on a decode cache hit.
When adding instructions, use the operand helpers for the target.

- All targets use `include/exec/gpr.h` to observe complete register values.
  Target helpers extract operands and merge partial results.
- RV64 and LoongArch64 share [operand helpers](include/exec/risc-gpr.h)
  and [decodetree handlers](include/exec/risc-insn.h). Use `GPR_INSN` for a
  single integer result and `WRITE_RD` in longer handlers. A write to register
  zero discards the value after evaluation so a load can still fault.
- AArch64 uses `reg` and `putreg` for the zero-register interpretation of
  register 31, and `reg_sp` and `putreg_sp` for the stack pointer.
- Both x86 targets use `target/i386/interp/operands.h`. Operand sizes are in
  bytes. `reg_read` and `reg_write` resolve high-byte encodings using REX.
  The replay handlers use the decoded register index, size and bit offset.

Read aliased inputs before writing a result. Vector helpers expose register
storage directly, so each instruction still controls lane merging, clearing
and partial updates on a fault. Tooling uses `include/exec/interp-control.h`.

Each family keeps its register views and diagnostic formatting in
`target/<family>/debug.c`. Tooling accesses them through the common
register API. The word interpreter resolves target-specific preparation
and completion at compile time. Its shared step contains no ISA switches.

On all five targets, `interp_step` returns the successor PC. The run loop in
`accel/interp/exec-loop.c` commits that PC, increments the instruction count
and reports retirement to plugins. A synchronous fault records the faulting
PC and resumes through the trap path. An AArch64 data abort leaves the count
unchanged, while a system-mode `SVC` saves the next PC and retires.
`exec-events.c` handles
board polling, timer deadlines and idle waits between instructions.

AArch64, LoongArch64 and RISC-V share the aligned fetch, instruction plugin
event and decode cache dispatch in `accel/interp/word-step.c.inc`. The
target supplies its decoder, execution checks and exception semantics.
RISC-V can fetch a second 16-bit parcel across a page boundary. The x86
targets share their own variable-length decoder and replay path. Both
cached and uncached x86 instructions return the correctly sized next IP.

`include/qemu/crc32.h` supplies raw, low-byte-first CRC
updates. Each caller chooses the polynomial, initial and final XORs, and
register writeback rules.

Each bus device's `DeviceClass` declares its checkpoint policy. Use `IO_CHECKPOINT_SAVED`
with an ID and transfer callback for a stateful device. Mark one primary
window for a saved device with multiple regions. Its bus resource and ID
identify the device independently of registration order. Stateless devices
use `IO_CHECKPOINT_STATELESS`. VirtIO transports, accelerators and the PCIe host use `IO_CHECKPOINT_BLOCKED`.

AArch64, LoongArch64 and RISC-V generate C decoders at build time with
`scripts/decodetree.py`. The generator, the complete AArch64
`target/arm/tcg/a64.decode` and `sme-fa64.decode` (vendored under `target/arm/`), LoongArch
`insns.decode` and RISC-V `insn16.decode` and `insn32.decode` come from
the QEMU commit recorded in [the source manifest](scripts/qemu-sources.json).
The manifest also pins SoftFloat, common integer and memory-operation headers,
and architecture helpers. It records local checksums for adapted files.
[QEMU-derived files](docs/qemu-derived-files.md) lists both the pinned files
and additional adapted files outside the manifest.
SoftFloat uses unsigned shifts for FP32 and FP64 sign bits and the
reciprocal square root table seed to avoid signed overflow.
The RISC-V scalar FP helper keeps `mstatus.FS` zero when
a Zfinx instruction sets a floating-point exception flag.
CI verifies their SHA-256 checksums. To check against the original Git objects,
run `python3 scripts/check-qemu-sources.py --qemu-src /path/to/qemu`.
Guest-specific scaled conversions and dot products use the upstream SoftFloat
parts API in `fpu/interp-float.c`. UART checkpoint state and CPU exception
delivery use AEMU's own interfaces.

The AArch64 interpreter checks instruction availability against the CPU model.
Extension hints keep their architectural NOP behavior on older CPUs.
It caches decoded operands and handlers across loop iterations. Each execution
still fetches the instruction and checks access in the current CPU state.
LoongArch builds its existing additional encodings from `insns-extra.decode`
alongside the upstream table.

## Guest instruction sets

All five Linux-user targets deliver synchronous CPU faults to guest signal
handlers. Signal return restores the guest context, including enabled floating-point
and vector state. The i386 target also supports legacy signal frames.

Atomic instruction semantics are guaranteed within one emulated CPU, including
guest task switches on that CPU. The interpreter can perform a 128-bit compare
and swap in software when the host lacks the corresponding atomic instruction.

See [instruction coverage by family](docs/cpu-models.md#guest-instruction-sets)
for instruction groups, privilege requirements and limitations.

## Differential instruction tests

Run the shared suite against a local QEMU checkout. The default covers all
five Linux-user targets. The x86 family runs the same cases for i386 and
x86_64. Use `--family` to limit a run, or `--extended` to include system
exceptions, vector state, and the additional control and fault probes.

See the [test guide](tests/tcg/README.md) for reference builds, commands and
the results checked by each family.

## CPU models and extensions

`-cpu help` lists the CPU models available in that executable. Each entry
describes the software it targets and the extensions it adds to the
listed baseline. `(+/-)` marks configurable extensions. Use
`-cpu MODEL,NAME=on` or `-cpu MODEL,NAME=off`. The shorter spellings
`-cpu MODEL,+NAME` and `-cpu MODEL,-NAME` also work. For example,
`-cpu Haswell,aes=off` disables AES on an x86 CPU. Numbers next to a model
refer to shared notes in the Limitations section. The loader and `info cpu` use the
same feature enumeration to obtain `AT_HWCAP` and `AT_HWCAP2`. The two x86
targets share [CPUID feature words](target/i386/cpu-features.h) between
model selection, instruction checks and guest CPUID queries.
Use `-icount 0 -cpu help` to see features that depend on the instruction-counted
clock. The help lists the default CPU separately from the baseline used for
extension comparisons.

```sh
build/aemu-system-aarch64 -cpu help
build/aemu-x86_64 -cpu help
build/aemu-system-riscv64 -cpu help
```

| Target | Linux-user default | System default |
| --- | --- | --- |
| i386, x86_64 | `Haswell` | `Haswell` |
| aarch64 | `max` | `neoverse-n2` |
| loongarch64 | `la664` | `la664` |
| riscv64 | `rva23u64` | `rva23u64` |

See the [CPU guide](docs/cpu-models.md) for the Intel ISA levels, Arm
vector lengths, LoongArch identification and RISC-V profiles. A guest
kernel can expose fewer features than the CPU advertises.

## Linux boot commands

All system targets accept `-kernel FILE`, `-append TEXT`, `--append-extra TEXT`
and `-initrd FILE`.
RISC-V accepts `-bios FILE`. These options also accept double
hyphens and `=VALUE`, and `-k`, `-a` and `-i` are short aliases. Long option
names must be written in full. Use `-help`, `-h` or `--help` for the available
options, kernel format, defaults and a boot example. Each system executable
provides one board. Use `-machine help` to list it and `-machine TYPE` or
`-M TYPE` to select it explicitly. The x86 targets use `pc`, AArch64 and
LoongArch use `virt`, and RISC-V uses `spike`. Use `-monitor help` to list
the available console modes. All five architectures accept `-cpu MODEL`
(`--cpu MODEL`) in both modes.

Each system emulator prints one ready-to-copy `-append '...'` line in
`--help`, with the same defaults whether you supply `-initrd` or not.
i386 and x86_64 share the PC defaults. An explicit `-append` replaces the
whole line, even when empty. Keep `console=` for serial output.

Use `--append-extra '...'` to add text to the default or to your own
`-append` value. The order of the two options does not matter. If either
option occurs more than once, its last value wins. AEMU joins nonempty
values with a space and leaves the text intact. Put the Linux `--`
separator inside the quoted text. Everything after it goes to PID 1,
including extra text if `-append` already contains the separator.

```sh
# Keep the board defaults and pass the command "echo ready" to a BusyBox initrd.
build/aemu-system-aarch64 -kernel Image -initrd initrd.cpio \
    --append-extra 'loglevel=7 -- echo ready'
```

The [shared defaults](include/hw/core/machine-boot.h) target short Linux
development runs. Each board supplies its console and early console
settings. LoongArch and RISC-V also set `swiotlb=64`.

All five system targets request `pty.legacy_count=0` and skip
`trace_eval_init`, `raid6_select_algo` and `calibrate_xor_blocks`.
Linux 7.3.9 installs default RAID6 and XOR implementations before
benchmarking. Skipping trace event map setup can affect how tracing
tools interpret events. Initcall names and behavior vary across kernels.

To disable kernel address randomization for debugging, use
`--append-extra nokaslr`. For a BusyBox initramfs that runs its arguments
as a command, use `--append-extra 'nokaslr rdinit=/init -- echo ready'`.
The `rdinit=` option clears earlier arguments that Linux would otherwise
forward to PID 1. The x86 `bzImage` decompressor handles `nokaslr`.
Direct ELF boot uses the linked kernel addresses.

For normal kernel initialization and tracing, use an explicit command
line like the examples below. The combined line can contain up to
4095 bytes before the terminating NUL. On LoongArch, `-initrd` still
prepends `initrd=<address>,<size>` and the prefix counts toward the limit.

```sh
build/aemu-system-i386 -kernel /path/to/i386/vmlinux \
    -initrd /path/to/i386/initrd.cpio -append 'console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200'

build/aemu-system-x86_64 -kernel /path/to/x86_64/vmlinux \
    -initrd /path/to/x86_64/initrd.cpio -append 'console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200'

build/aemu-system-aarch64 -kernel /path/to/arch/arm64/boot/Image \
    -initrd /path/to/aarch64/initrd.cpio -append 'console=ttyAMA0 earlycon'

build/aemu-system-loongarch64 -kernel /path/to/loongarch64/vmlinux \
    -initrd /path/to/loongarch64/initrd.cpio \
    -append 'console=ttyS0 earlycon=uart8250,mmio,0x1fe001e0,115200 swiotlb=64'

build/aemu-system-riscv64 -m 1G -bios /path/to/fw_dynamic.bin \
    -kernel /path/to/arch/riscv/boot/Image -initrd /path/to/riscv64/initrd.cpio \
    -append 'console=ttyS0 earlycon=sbi swiotlb=64'
```

For x86, `-kernel` accepts a matching Linux `bzImage` (including a packaged
`vmlinuz`) with boot protocol 2.12 or later. AEMU enters the 32-bit or
64-bit payload and runs the kernel's own decompressor. An uncompressed
ELF skips that step. Use the matching i386 or x86-64 emulator.

To boot a trusted Ubuntu or Debian disk, [extract its kernel and matching
initrd](tests/functional/distro/README.md#extract-a-kernel-and-initrd)
without mounting it. The tool prints a direct boot command with a temporary
write layer. You can also [build a guest kernel and package its modules](tests/functional/distro/README.md#build-a-distribution-kernel).

```sh
python3 tests/functional/distro/extract.py --arch x86_64 --output build/guest-boot ubuntu.qcow2
```

For RISC-V, use the generic OpenSBI `fw_dynamic.bin` with an S-mode Linux
`Image`. The RISC-V board loads OpenSBI into RAM at `0x80000000` and passes
it the Linux entry address and DTB.
If the kernel is already bundled with OpenSBI, pass `-kernel fw_payload.elf`
and omit `-bios`. This path uses a 64 KiB DTB window at `0x40000000`.
Both boot paths use the same memory map for checkpoint restore. The smoke
runner uses `OPENSBI_BIN` if set and defaults to
`/usr/lib/riscv64-linux-gnu/opensbi/generic/fw_dynamic.bin`.

LoongArch passes the runtime DTB to Linux through an EFI configuration
table. The smoke kernel enables `CONFIG_EFI` and disables `CONFIG_BUILTIN_DTB`
so Linux reads the board memory map. A built-in DTB supplies its own device
description. Use `-c tlb_mhit` to check for multiple matching TLB entries.

The LoongArch device tree maps the 64 KiB ISA port space at physical address
`0x18000000`. Reads from empty ports return all ones and writes are ignored.
Linux can probe i8042 directly and detect the absence of a PS/2 controller.
The default command line allows this probe.

### Boot state

For direct ELF boot, x86_64 enters Linux at its physical `startup_64` entry
with an identity-mapped page table, long-mode code segment, and the address
of `boot_params` in RSI. The smoke configuration disables
`CONFIG_IA32_EMULATION` and `CONFIG_X86_X32_ABI`. The external initrd
contains a 64-bit `/init`.

Use the i386 executable for a 32-bit kernel. Both PC targets provide a
single CPU, E820 memory map, serial console, PIC, PIT and ACPI S5 poweroff.

AArch64 boots at EL1 with a generated device tree, GICv2, architected timer,
PL011 and PSCI poweroff. Linux can reset the first EL1 breakpoint and
watchpoint register pairs during boot. These registers read as zero and
ignore writes. Guest hardware breakpoints and watchpoints do not fire.

AArch64, LoongArch64 and RISC-V build their device
tree templates with `dtc` and `xxd`. The system emulators use libfdt to fill
the memory map, boot arguments and initial ramdisk properties at startup.

## System devices

Use `-device help` to list models by category. Every model name ends in
`-mmio` for a fixed platform slot or `-pci` for a PCI function. PCI BARs
can also map registers into memory. The suffix identifies how the board
attaches the device. The Monitor uses the same model names.

Use `-device MODEL,help` to inspect one model. For a test device this
also names the corresponding [driver interface](#accelerators). Neither
query requires a kernel.

```sh
build/aemu-system-x86_64 -device help
build/aemu-system-x86_64 -device virtio-blk-pci,help
build/aemu-system-x86_64 -device nvme-pci,help
```

The board assigns resources in command-line order within each bus.

- Fixed platform devices use one 4 KiB memory-mapped I/O (MMIO) window
  and one interrupt per instance. The PC boards expose four slots through
  ACPI. LoongArch64 has seven slots. AArch64 and RISC-V have eight each.
- PCIe devices use slots 1–31 on bus 0, function 0. The board creates
  the host bridge when you add a PCIe device.

### Attach a device

Use one `-device MODEL[,KEY=VALUE,...]` argument per device. AEMU follows
QEMU's option syntax with its own model names. Specify files, directories
and network settings directly on the device.

For example, attach a temporary disk overlay and a read-only directory.

```sh
build/aemu-system-x86_64 -kernel vmlinux -initrd initrd.cpio \
    -device virtio-blk-pci,file=system.qcow2,format=qcow2,snapshot=on \
    -device virtio-9p-pci,path=./source,mount_tag=source
```

VirtIO models accept the same properties on both buses. For networking,
choose one of `backend=user` and `fd=FD`. AEMU requires an explicit choice.

| Resource | MMIO | PCI | Required properties |
| --- | --- | --- | --- |
| Disk | `virtio-blk-mmio` | `virtio-blk-pci` | `file=FILE` |
| Directory | `virtio-9p-mmio` | `virtio-9p-pci` | `path=DIR,mount_tag=TAG` |
| Network | `virtio-net-mmio` | `virtio-net-pci` | `backend=user` with libslirp or `fd=FD` |
| Console | `virtio-console-mmio` | `virtio-console-pci` | `path=SOCKET` or `fd=FD` |
| Vsock | `virtio-vsock-mmio` | `virtio-vsock-pci` | `port=PORT` and either `path=SOCKET` or `fd=FD` |
| Entropy | `virtio-rng-mmio` | `virtio-rng-pci` | None |
| UTC clock | `virtio-rtc-mmio` | `virtio-rtc-pci` | None |

Disk images default to read-write. Directory exports default to read-only
and use host process credentials. The [checkpoint restrictions](#checkpoints)
apply to both transports.

### Guest communication

Use `hostfwd` on a `backend=user` NIC to forward an IPv4 TCP or UDP port.
The syntax is `tcp:HOST:PORT-GUEST:PORT` or `udp:HOST:PORT-GUEST:PORT`.
Empty addresses default to host loopback and the first Slirp DHCP address
(`10.0.2.15`). Repeat the property for additional ports. The guest must
configure its NIC and start the service.

```sh
build/aemu-system-x86_64 -cpu x86-64-v3 -kernel bzImage -initrd initrd.img \
    -device virtio-blk-pci,file=ubuntu.qcow2,snapshot=on \
    -device virtio-net-pci,backend=user,hostfwd=tcp:127.0.0.1:2222-:22 \
    -append 'console=ttyS0 root=/dev/vda1 rootwait rw'
```

Slirp blocks guest access to host loopback by default. Replies to a
local UDP client require `hostloopback=on`, which also permits the guest
to reach other services on host loopback. Enable it only for a trusted
guest. For example, `-device virtio-net-mmio,backend=user,hostloopback=on,hostfwd=udp::5555-:5555`.

Console and vsock use a connected Unix stream socket supplied as `fd=`
or a host listener at `path=`. The caller retains its original descriptor.
Both buses use the same device implementations.

- `-device virtio-console-pci,path=console.sock` connects at startup.
  Linux exposes one port as `/dev/hvc0` with `CONFIG_VIRTIO_CONSOLE`.
  The serial Monitor remains independent.
- `-device virtio-vsock-pci,guest-cid=3,port=1234,path=service.sock` lets
  a guest with `CONFIG_VIRTIO_VSOCKETS` open a bidirectional stream to
  host CID 2, port 1234. AEMU connects to that Unix listener on demand.
  Each device serves one guest-initiated connection at a time. Use
  `path=` for repeated connections. A connected `fd=` serves a single
  session and later connection attempts receive a reset.
  The guest CID defaults to 3. Datagram, seqpacket and host-initiated vsock
  connections are unsupported.

### PCIe

For example, boot a raw NVMe disk with a separate read-only VirtIO disk
and a hardware random number generator. The guest kernel needs built-in
PCI, NVMe, filesystem and console drivers or a suitable initrd.

```sh
build/aemu-system-x86_64 -m 2G -kernel vmlinux \
    -device nvme-pci,file=root.raw \
    -device virtio-blk-pci,file=data.raw,readonly=on \
    -device virtio-rng-pci \
    -append 'console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200 root=/dev/nvme0n1p1 rootwait rw'
```

Use `root=/dev/nvme0n1` for an unpartitioned filesystem.
NVMe, VirtIO-PCI and VirtIO-MMIO use the same [block layer](block/README.md).
Images open read-write by default. Use `readonly=on` to expose a read-only
disk or `snapshot=on` to give the guest a writable temporary overlay.
Do not attach the same writable file to multiple controllers. Close other
writers, including QEMU, before opening an image or its backing files.
A host disk write, flush or close error makes an otherwise successful
system emulator exit with status 1. See [block image handling](block/README.md).

```sh
-device nvme-pci,file=ubuntu.qcow2,format=qcow2,snapshot=on
-device virtio-blk-pci,file=work.qcow2,format=qcow2,backing=on
-device virtio-blk-mmio,file=data.raw,format=raw,readonly=on
```

The default `format=auto` detects QCOW2 by its magic number. Specify
`format=raw` for a raw file whose first bytes could resemble QCOW2.
The [QCOW2 backend](block/README.md#qcow2-compatibility) detects the
compression method from the image header. Guest writes use ordinary clusters.
Backing chains need explicit `backing=on` and local files in the same
directory. Only enable this for a trusted image. See the
[distribution boot tests](tests/functional/distro/README.md) for preparing
a private disk and checking its contents after poweroff.

| Command line | Guest interface |
| --- | --- |
| `-device nvme-pci,file=FILE[,disk-options]` | [NVMe 1.4](hw/nvme/README.md), one namespace per controller, MMIO registers and doorbells in BAR0 |
| `-device mi300x-pci` | [AMD Instinct MI300X](hw/accel/mi300x/README.md) with GPUVM, compute queues and SDMA |
| `-device b200-pci` | [SM100a test device](hw/accel/b200/README.md#transport-and-launch) with AEMU command registers in BAR0 and local memory in BAR2 |
| `-device gb100-pci[,vram=SIZE]` | [Experimental NVIDIA B200 endpoint](tests/functional/b200/nvidia/README.md) for the NVIDIA R580, R595 and R620 Linux drivers |
| `-device wormhole-pci` | Tenstorrent Wormhole B0 with autonomous execution and [Linux driver test](tests/functional/wormhole-linux/README.md) |

Use `,,` for a literal comma in a property value. Mount tags must be
unique across both transports. Linux needs `CONFIG_VIRTIO_PCI` and the
same device-specific drivers as the MMIO transport. Use `CONFIG_PCI_MSI`
for message interrupts. Boot with `pci=nomsi` to test shared INTx.

| Board | ECAM base | Low PCI memory window | Interrupt delivery when PCIe is enabled |
| --- | --- | --- | --- |
| i386 and x86_64 | `0xf0000000` | `0xc0000000–0xefffffff` | I/O APIC inputs 16–19, local APIC MSI |
| AArch64 | `0x0f000000` | `0x10000000–0x3fffffff` | GICv2 INTIDs 36–39, GICv2m 64–127 |
| RISC-V64 | `0x30000000` | `0x50000000–0x7fffffff` | APLIC sources 10–13, M/S IMSIC |
| LoongArch64 | `0x30000000` | `0x40000000–0x7fffffff` | PCH-PIC 16–19, PCH-MSI 64–255 through EXTIOI |

Each root bus exposes 1 MiB of ECAM. The PC also supports configuration
ports CF8/CFC and advertises PCI through ACPI. The other machines use the
generic ECAM device-tree binding. RISC-V PCI guests need AIA support in
OpenSBI and Linux. LoongArch PCI guests need PCH-PIC, PCH-MSI and EIOINTC.
The UART and fixed devices follow the newly selected interrupt controller.

With PCIe enabled, the board also advertises a **high PCI memory window**
through ACPI `_CRS` or device-tree `ranges`. With the default RAM size it
spans 32–64 GiB (`0x800000000` through `0xfffffffff`, inclusive). The
window starts at the first naturally aligned address above all RAM and
ROM. It shrinks by powers of two near the board's physical address limit
and is omitted if less than 1 GiB remains. The window consumes address
space only and leaves the configured RAM size unchanged.

The bridge prefers the high window for prefetchable 64-bit BARs. Other
BARs and expansion ROMs use the low window. On i386 the bridge first tries
to fit all BARs below 4 GiB for non-PAE guests. If they do not fit, it
retries with the high window. For example, two `-device wormhole-pci`
options work on all five boards, with PAE required on i386 to reach the
high BARs. Use `info mtree -f` in the Monitor to see both windows and
`info pci` to see the live BAR addresses after guest relocation.

Each endpoint provides 4 KiB of configuration space, a Device Serial Number
extended capability, Function Level Reset (FLR) and PCI power management.
FLR resets one function. D3hot pauses its work until D0 without losing
queue or BAR state. `info pci` displays the power state and effective
memory decoding and bus mastering settings.

PCI devices can access RAM through their [DMA address spaces](hw/pci/README.md)
only in D0 with bus mastering enabled. MSI-X implements per-vector and
function masks and a pending-bit array.
The model is a single root bus with memory BARs and direct DMA. It omits
bridges to secondary buses, hotplug, IOMMU translation, peer-to-peer DMA
and PCIe link timing.

### Accelerators

Choose a model by the interface your guest uses. `-device help` lists
driver interfaces under `Accelerator devices` and the
[AEMU command registers](hw/accel/README.md#aemu-command-registers)
under `Test devices`. Models in the same row share a compute engine.
Each instance has its own state.

| Compute engine | Guest driver and model | AEMU test models |
| --- | --- | --- |
| [AMD MI300X](hw/accel/mi300x/README.md), gfx942 wave64 and MFMA | amdgpu/KFD with `mi300x-pci` | `mi300x-mmio` for HSA dispatch packets |
| [Tenstorrent Wormhole B0](hw/accel/README.md#wormhole-pcie), RV32 and Tensix | tt-kmd with `wormhole-pci` | `wormhole-mmio` for NoC, DMA and clock stepping |
| [NVIDIA B200](hw/accel/b200/README.md), SM100a SASS and Tensor Core operations | NVIDIA R580, R595 and R620 with `gb100-pci` | `b200-mmio` and `b200-pci` for QMD, GPFIFO and CUBIN launches |
| Arm Ethos-U65-256, quantized inference and DMA | Linux Ethos-U DRM with `ethos-u65-mmio` | None |

For example, use the Arm driver and the Wormhole test registers in the same guest.

```sh
build/aemu-system-aarch64 -kernel Image -initrd initrd.cpio \
    -device ethos-u65-mmio -device wormhole-mmio
```

For B200, `b200-pci` tests DMA and interrupts with 16 MiB of local
memory. Choose `gb100-pci` for the experimental NVIDIA driver path,
which implements a subset of GSP-RM. Each board defaults to 512 MiB of
local memory. Use `-device gb100-pci,vram=2G` to change it independently
of guest RAM. The range is 512 MiB to 256 GiB. BAR1 starts at 256 MiB.
The guest can [resize the window](hw/pci/README.md#resizable-bars) in
power-of-two steps up to the configured framebuffer size, subject to
available PCI address space.

### Direct CUDA execution on the host

`make -j8 cuda` builds a host CPU launcher, `libaemu-cuda.so` and opt-in
Linux x86-64 CUDA 12 and 13 runtime adapters. The same SM100a interpreter
also powers `b200-mmio`, `b200-pci` and `gb100-pci`. Try a kernel without a
guest OS, GPU or CUDA installation.

```sh
make -j8 check-cuda
python3 tests/functional/cuda/fixture.py --output build/direct.cubin
build/aemu-cuda build/direct.cubin --coverage
build/aemu-cuda build/direct.cubin --run globals --arg u32=7 --arg out=12:build/result.bin
od -An -tu4 build/result.bin
```

The expected words are `49 0 7`. See the [host CUDA guide](cuda/README.md)
for supported modules, tensor map encoding, event-linked stream capture,
CUTLASS grouped and sparse GEMM, FlashInfer paged decoding and quantized
Stories260K inference.

### CUDA inference on an emulated B200

The [llama.cpp test](tests/functional/b200/nvidia/README.md#llamacpp)
boots x86-64 Linux, loads NVIDIA's driver and runs unmodified
`llama-simple` with the Stories260K GGUF model. The driver reports five
Transformer layers and the output layer on CUDA. A 341-token continuation
of `Once upon a time` matched the CPU-only build byte for byte. The
[quantized inference tests](tests/functional/b200/nvidia/README.md#quantized-inference)
exercise Q4_0 and Q8_0 with Stories15M, and Flash Attention with
Stories42M, SmolLM2-135M and Qwen2.5-0.5B. The [Mixtral probes](tests/functional/b200/nvidia/README.md#mixtral)
check expert selection and grouped products with ordinary attention.
These are short checks of specific workloads. Guest timings do not predict hardware throughput.

The [B200 tests](hw/accel/b200/README.md#validation) run linked GPU kernels
on all five system targets through `b200-mmio` and `b200-pci`. The separate
[NVIDIA driver tests](tests/functional/b200/nvidia/README.md) run CUDA 12.8
and [CUDA 13.5](tests/functional/b200/nvidia/README.md#cuda-135-applications)
applications on x86-64 Linux using `gb100-pci`. The
[driver checks](tests/functional/b200/nvidia/driver-checks.md) also run
on AArch64 Linux with R620 and 64 KiB pages. They cover UVM migration,
PCIe atomics, process isolation and NVML queries.

The x86-64 samples cover device queries,
vector addition, reductions, atomics, streams, transpose, scan, matrix
multiplication, cuBLAS SGEMM and a Tensor Core kernel. Optional samples
exercise strided batched GEMM, a cooperative grid, a cuFFT round trip
and [CUDA texture and surface objects](tests/functional/b200/nvidia/texture.cu).
The [cuDNN checks](tests/functional/b200/nvidia/README.md#cudnn-inference)
cover fused convolution, pooling, batch normalization, MNIST-12 and
pretrained ResNet-18 and ResNet-50. Both ResNet tests compare FP16
intermediates with NumPy and require Tensor Core and tensor transfer
instructions in the guest trace. [ViT-B/16 and TensorRT](tests/functional/b200/nvidia/README.md#vit-b16-and-tensorrt)
cover a 12-block Transformer and guest-built inference engines. The
TensorRT tests exercise dynamic FP16 convolution, ONNX classification
with MNIST, ResNet-18 and ViT-B/16, INT8 and FP8 attention, and NVFP4
projection. The [optional engine cache](tests/functional/b200/nvidia/README.md#reuse-an-engine-across-boots)
avoids rebuilding a network on each guest boot. The [b6500 probes](tests/functional/b200/nvidia/README.md#qwen3-smolvlm-and-quantized-kv-caches)
compare CPU and CUDA greedy tokens for Qwen3, image-conditioned SmolVLM
and two-turn SmolLM2 decoding with quantized KV caches.

The [GPT-2 and Pythia checks](tests/functional/b200/nvidia/README.md#gpt-2-and-pythia)
compare quantized projections, GELU and KV replay. The guide records a
GPT-2 Q4_1 prompt for which the CPU and CUDA greedy continuations differ.
The [Blackwell attention test](tests/functional/b200/nvidia/cutlassFmha.cu)
runs CUTLASS forward attention with FP16 and FP8 inputs and checks causal
masking. The [inference samples](tests/functional/b200/nvidia/README.md#single-gpu-inference-checks)
also cover grouped-query decoding, paged MLA, FlashInfer split-KV decoding,
GPU quantization followed by NVFP4 and MXFP4 GEMM, a top-2 FP8 mixture
of experts and paired-CTA sparse GEMM with FP4 and FP6 inputs. The
[cuSPARSELt test](tests/functional/b200/nvidia/sparse.cpp) checks 2:4
sparse GEMM with FP16, INT8 and FP8 inputs.

Additional [functional checks](tests/functional/b200/nvidia/README.md#functional-checks)
cover dependent launches, recursive CUDA quicksort, host and device CUDA
Graphs, VMM aliases, managed memory and fault replay, asynchronous allocation, two-CTA TMA
multicast, two-GPU PCIe copies, error reporting, cuBLAS and cuBLASLt
FP16/BF16 GEMM, CUTLASS SM100 GEMM and a small Transformer decoder block. The
[Stories260K test](tests/functional/b200/nvidia/README.md#stories260k-inference)
generates text with pretrained weights and checks every CUDA logit and
greedy token against llama2.c. AEMU emulates the firmware protocol in C.
Only the optional guest tests need NVIDIA software. The simulator runs
without a physical GPU.

### Other accelerator workloads

The [MI300X PCIe test](tests/functional/mi300x-linux/README.md) dispatches a
linked AMDHSA code object from Linux without a kernel driver. The separate
[driver tests](tests/functional/mi300x-linux/KFD.md) boot x86-64 Linux
with amdgpu and KFD, run the distribution's `rocminfo`, exercise
libdrm submissions and check GPU results through libhsakmt, ROCr and
[HIP](tests/functional/mi300x-linux/HIP.md). The model exposes a single
compute complex. It implements firmware protocols, with limitations
including unsupported PSP trusted applications and video codecs.

For Wormhole, the [TT-Metalium host examples](tests/functional/tt-metal/README.md)
use the official C++ runtime and JIT with the AEMU chip model. The
[Linux device kernel test](tests/functional/tt-kernel/README.md) loads the
upstream elementwise and matrix kernels through tt-kmd on all five guest
architectures. The host C++ examples and guest Linux driver tests use
different interfaces to the same simulator.

See the [register maps, examples,
coverage and limitations](hw/accel/README.md). Run
`python3 tests/functional/accelerator/check.py --build-dir build` to test
native workloads on all five boards.

### VirtIO

VirtIO-MMIO devices use `virtio,mmio` in the device tree and `LNRO0005` in ACPI.

Use `-device virtio-blk-mmio,file=FILE[,disk-options]` once per raw or QCOW2 disk.
The [disk options](block/README.md) match the PCI transports. For a disk root,
build `CONFIG_VIRTIO_MMIO`, `CONFIG_VIRTIO_BLK` and the root filesystem driver
into the guest kernel or include them in the initrd used to mount the root.
Use `root=/dev/vda` for a filesystem on the entire image or
`root=/dev/vda1` for its first partition.

- `-device virtio-rng-mmio` provides host entropy to the guest through
  `CONFIG_HW_RANDOM_VIRTIO`, normally available as `/dev/hwrng`.
- `-device virtio-rtc-mmio` exposes the machine's UTC clock as a read-only VirtIO
  device. Linux 6.16 and newer can expose it as `/dev/rtcN` with
  `CONFIG_VIRTIO_MMIO`, `CONFIG_RTC_CLASS`, `CONFIG_VIRTIO_RTC` and
  `CONFIG_VIRTIO_RTC_CLASS`. The device is absent by default. Linux can
  initialize system time from the RTC selected by `CONFIG_RTC_HCTOSYS_DEVICE`
  when `CONFIG_RTC_HCTOSYS` is enabled. Check `/sys/class/rtc/rtc*/name`
  to identify each device.
- `-device virtio-net-mmio,backend=user` attaches a NIC with a userspace IPv4 network and DHCP.
  This backend needs [libslirp](#build). A caller can use `-device virtio-net-mmio,fd=FD` with a
  connected Unix datagram or sequenced-packet socket instead. The guest needs
  `CONFIG_VIRTIO_NET`. Use `make SLIRP=0` to build with the socket backend only.
- `-device virtio-9p-mmio,path=DIR,mount_tag=TAG[,readonly=on|off]` adds an export with a
  unique mount tag. Tags contain up to 63 ASCII letters, digits, periods,
  underscores or hyphens. Exports are read-only by default. Use `readonly=off`
  to enable writes for an export. The host uses Linux `openat2` to confine
  lookups to the export. With `CONFIG_NET_9P_VIRTIO` and `CONFIG_9P_FS`, a guest
  can use `mount -t 9p -o trans=virtio,version=9p2000.L,ro src /mnt/src`
  after creating the mount point. Use `rw` for a writable export.

Disk and directory options accept keys in any order. Write a literal comma in a path as
`,,`, and quote the entire argument when the path contains spaces. These
options attach two raw disks and two independently tagged shares.

```sh
build/aemu-system-x86_64 -kernel vmlinux -initrd initrd.cpio \
  -device virtio-blk-mmio,file=first.raw,readonly=on \
  -device virtio-blk-mmio,file=second.raw \
  -device virtio-9p-mmio,path=/host/source,mount_tag=src \
  -device virtio-9p-mmio,path=/host/output,mount_tag=out,readonly=off
```

All system targets default to 4 GiB of guest RAM. Use `-m [size=]SIZE[M|G]`
to override the default. Bare numbers count MiB, so
`-m 1024`, `-m size=1024M` and `-m 1G` all set 1 GiB. Scripts that used
a bare number for GiB can add the `G` suffix.
The PC boards map up to 3 GiB of RAM below the MMIO window and place additional
RAM at 4 GiB. The board limits are 63 GiB on i386 and 1023 GiB on x86_64.
Linux kernels that removed `CONFIG_HIGHMEM64G` use only the RAM below the
4 GiB address boundary on i386. Use x86_64 for large RAM with those kernels.
The system-mode serial console reads from stdin and writes to stdout on
all five targets. Active device and console polls have independent deadlines,
both initially set to 10000 completed instructions. Host-paced timers use
a 256-instruction sampling interval. With `-icount` and in flat system cores,
the next timer deadline translates directly to an instruction boundary.
A timer can become pending while its interrupt is masked. The CPU checks
interrupt delivery before the next instruction. An idle board waits in
`ppoll()` for console or device input and the next timer capable of waking
the CPU. A halted flat core returns to the caller.

## Logging

Use `-d help` to list the available log items. Separate `-d` from its argument
with a space. Combine items with commas and use `-D FILE` to redirect logs
from stderr. For example,
`-d int,unimp,guest_errors -D faults.log` captures exceptions and unsupported
instructions. Use `-d history` for bounded PC history in the monitor.
`-d exec,cpu,fpu` records instruction addresses and dumps integer and
floating-point registers before each instruction. `-d all` can generate
large logs very quickly.

For a boot that stops before the first Linux message, use
`-d boot -D boot.log`. The first records show the selected machine, CPU,
RAM, clock, boot files, configured command line and requested devices.
`boot ready` gives the initial or restored PC after board setup succeeds.
LoongArch may prepend initrd coordinates to the displayed arguments.
Keep these logs private if boot arguments contain credentials.
The Monitor's `info block` and `info network` show the same configuration.
For example, `format=auto` indicates format detection was requested.
Use `info qtree`, `info pci` and `info irq` for live board state.

All system targets provide `page` for the entry PC and memory map, `mmu`
for address translations, `timer` for scheduling and idle events,
`virtio_blk` for block requests and interrupts, and `gb100` for NVIDIA
firmware messages, DMA and kernel dispatch. Add `gb100_cmd` to trace
pushbuffer methods and QMD dependencies. LoongArch also provides
`ptw`. Linux-user accepts `-strace` or `-d strace` for system calls.

## Linux user-mode ABI

The Linux user-mode ABI supports a subset of Linux system calls for
single-threaded executables. All five targets load ELF segments and
manage guest mapping permissions through the same memory backend. i386 uses
a reserved 32-bit address window. The 64-bit targets place guest mappings
in available host address ranges. Guest mappings use the host page size.
The backend implements `brk`, `mmap`, `mprotect`, `munmap` and `mremap`,
including the i386 `mmap2` ABI. All five targets share the supported file and
descriptor operations, including `openat`, `close`, `lseek`, `pipe2`,
`getdents64`, `dup`, `dup3`, `pread64`, `pwrite64`, `readv`, `writev`, `preadv`,
`pwritev`, `fsync`, `fdatasync`, `fchmod`, `ppoll` and a subset of `fcntl` and
terminal `ioctl`. Scalar and vector I/O use one host call for the accessible
prefix of the guest buffers. Positioned I/O preserves the file position. The x86 ABIs also provide
`dup2` and `poll`. Guests use host descriptor numbers directly. The loader
closes both ELF files before execution. AEMU resolves the main executable's
absolute path at startup for `/proc/self/exe`, including lookups through a
duplicated process directory descriptor. As in QEMU Linux-user, this path
stays fixed after a rename or unlink. Reopening it can fail or open a
replacement file. An ordinary directory entry named `exe` retains its usual
meaning.

On each open, Linux-user supplies guest views of `/proc/self/auxv`,
`/proc/self/cmdline` and `/proc/self/maps`. They use the initial auxiliary
vector, original argument list and current guest mappings respectively.
Paths through `/proc/<pid>` and relative opens on the process directory work
too. AArch64, LoongArch64 and RISC-V64 also supply a single-CPU
`/proc/cpuinfo`. Both x86 targets use the host file as in QEMU Linux-user.
Other procfs files can describe the host process.

Linux-user runs one process with one thread. It reports CPU 0 in a
single-CPU affinity mask. Process and thread creation, including `fork`
and `clone`, return `ENOSYS`. For programs that require them, use a
system emulator and a Linux kernel. Use `-d unimp` to log syscall
numbers that return `ENOSYS`.

- `nanosleep` and `clock_nanosleep` accept relative waits. The latter also
  supports absolute deadlines. With `-icount`, a sleep advances virtual time
  without retiring extra instructions. Descriptor waits use host time.
  A timeout in poll, select or epoll also advances the instruction clock
  by the requested wait, leaving the CPU time counters unchanged.
- Futex waits compare the 32-bit value and return `EAGAIN` on mismatch.
  A matching timed wait expires with `ETIMEDOUT`. A matching untimed wait
  returns `EDEADLK` because there is no other guest thread to wake it.
  Wake operations return zero waiters. The bitset variants validate their
  masks. Interprocess futex synchronization and PI operations are unsupported.
- `select`, `pselect6`, `eventfd`, `epoll` and `timerfd` use host descriptors.
  With `-icount`, absolute timerfd deadlines return `EOPNOTSUPP` because the guest and
  host clock epochs differ.
- Socket calls cover stream and datagram I/O, socket pairs, bind, listen,
  accept, connect, name queries and common socket options. i386 also
  supports the legacy `socketcall` interface. `sendmsg` and `recvmsg`
  support scatter/gather buffers without ancillary data.

The build generates the syscall number tables from
[linux-user/syscall.tbl](linux-user/syscall.tbl). The optional last column
maps Linux names to a common handler. The guest ABI determines flags and
structure layouts. In x86-64 Linux-user, `int 0x80` selects the i386 register
and structure ABI and `syscall` selects the native x86-64 ABI.
To compare the supported numbers and names with a local QEMU checkout, run
`python3 scripts/gen-linux-syscalls.py linux-user/syscall.tbl --qemu-src /path/to/qemu`.
Ordinary builds only need the local table.

Every executable accepts `-h` and `--help`. Help goes to stdout and exits
with status 0. Bad command lines exit with status 2 and ELF loading errors
exit with status 1. Linux-user `uname` reports the guest architecture and
`set_tid_address` returns the single guest thread's ID. Guest handlers,
signal masks, alternate stacks and signal return support synchronous CPU
exceptions. Asynchronous guest signal delivery is unavailable. `ppoll`
validates a guest signal mask and leaves the host mask alone. A fatal guest signal
uses the default Linux disposition after interpreter cleanup. An out-of-range
RAM access in an embedded Linux-user core returns `AEMU_CORE_FAULT` with the
guest address in `detail`.

Linux-user time counters use the same time source as `CLOCK_MONOTONIC`
at the counter frequency of each architecture. The [guest time](#guest-time)
option controls their rate. RISC-V `instret` always counts retired
instructions, independently of the time and cycle counters.

Run `make -j8 check-frontend` to build and test these conventions. The tests compare every CPU preset and both
settings of each advertised feature switch with the running CPU. Linux-user
probes read the actual ELF auxiliary vector and check CPUID, AArch64 ID
registers, LoongArch CPUCFG or RISC-V hwprobe. Representative instructions
are executed with their required extensions enabled and disabled.

For a custom output directory pass
`--build-dir DIR`. Pass `--stat` to verify the statistics output of a
`STAT=1` build. Pass `--plugins` with a `PLUGIN=1` build to check instruction
bytes, cache replay, data accesses, traps and completion.
Build `all build/aemu_ref.so` and pass `--require-reference` to include the
difftest, cosim and checkpoint tests on a clean build.

## External Linux boot matrix

The [prebuilt kernel guide](tests/functional/linux-boot/README.md#test-the-published-kernels)
shows how to run both [cross-gcc releases](https://github.com/rrwhx/cross-gcc/releases)
on all five targets. CI downloads the kernel and BusyBox initrd together,
checks the archive checksum and runs the guest under both clock modes.
The [manual workflow](.github/workflows/linux-source.yml) builds kernels
from source for tests that need a specific driver or kernel configuration.

Use the [external image runner](tests/functional/linux-boot/README.md#external-linux-boot-matrix)
to check BusyBox, 9p and CoreMark across existing guest images.

## Reproduce the Linux and CoreMark checks

After [configuration](#configure-a-build-directory), run `make -C build -j8 check`. It builds the required
artifacts and runs the following suites. CI uses the same entry points.
The guest programs need the [guest toolchains](tests/guest_toolchain.py).
The block tests use `qemu-img` from `qemu-utils`.

| Target | Coverage |
| --- | --- |
| `check-frontend` | CPU and CLI, Linux user ABI, core libraries, device discovery, Monitor, and the LoongArch reference library |
| `check-block` | Raw and QCOW2 images, compression, snapshots, backing chains and write failures |
| `check-pci` | DMA, lifecycle, PCI, VirtIO, NVMe and GB100 protocol tests |
| `check-devices` | Both `check-block` and `check-pci` |
| `check-engines` | Host computation on SM100a, MI300X, Wormhole and Ethos-U65 without a guest kernel or vendor drivers |
| `check-accelerators` | `check-engines` and freestanding guests in both clock modes |
| `check-cuda` | SDK-free CUDA module, ABI, CLI, runtime, numeric and fault checks for both supported Runtime versions |
| `check-cuda-sdk` | Optional [installed toolkit comparison](cuda/README.md#validation) with `CUDA_SDKS` |
| `check-maintenance` | Check tracked files for private workspace paths, verify QEMU provenance and documentation links, and check C formatting. Select the formatter with `CLANG_FORMAT`. |
| `check-sanitize` | Separate ASan and UBSan build of the host device, CUDA and engine tests under `BUILD_DIR/sanitize` |

The guest checks cover all five architectures. `STAT=1`
and `PLUGIN=1` enable their matching frontend assertions. For example,

```sh
./configure --build-dir=build/ci --cc=clang --enable-stat --enable-plugins
make -C build/ci -j8 check
make -C build/ci -j8 check-sanitize
```

Run the Linux and [distribution boots](tests/functional/distro/README.md)
separately with the selected kernel and disk inputs. See the
[v0.3.0 measurements](docs/releases/v0.3.0.md#coremark-baseline) for
the workload, compiler versions and timing boundaries.

For a small kernel and an external initrd, follow the
[Linux and CoreMark guide](tests/functional/linux-boot/README.md). It covers
stock kernels, boot diagnostics, timeouts, serial input, restore and disk
persistence. For distribution images see the [login and shutdown checks](tests/functional/distro/README.md#measure-a-serial-login-and-poweroff).

## RISC-V user-mode profile

The default `rva23u64` profile uses 128-bit vector registers. See the
[RISC-V profile](docs/cpu-models.md#risc-v-user-mode-profile) for vector
options, extension discovery and tagged addresses.
