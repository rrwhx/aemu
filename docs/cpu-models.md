# CPU models and instruction coverage

Use the [command examples](../README.md#cpu-models-and-extensions) to inspect a
binary. The tables describe the implemented subset. For changes to a CPU,
check the enabled and disabled cases with [differential tests](../tests/tcg/README.md).

## CPU models and extensions

| System target | Default | Example CPU models |
| --- | --- | --- |
| i386 | `Haswell` | `i686`, `Nocona`, `IvyBridge`, `Skylake-Server`, `DiamondRapids`, `max` |
| x86_64 | `Haswell` | `x86-64-v1` through `x86-64-v4`, the same named Intel presets as i386, `max` |
| AArch64 | `neoverse-n2` | `cortex-a53`, `cortex-a76`, `neoverse-v1`, `cortex-a710`, `max-v8`, `max-v9`, `max` |
| RISC-V64 | `rva23u64` | `rv64gc`, `sifive-u54`, `rva22u64`, `rva23u64`, `max` |
| LoongArch64 | `la664` | `la464`, `la664` |

A fresh system boot uses the board's default CPU unless you pass `-cpu`.
With `-restore`, the saved CPU takes precedence over the board default.
An explicit `-cpu` must match the [saved CPU configuration](../README.md#checkpoints).

`-cpu help` lists the CPU models available in that executable. Each entry
describes the software it targets and the extensions it adds to the
listed baseline. `(+/-)` marks configurable extensions. Use
`-cpu MODEL,NAME=on` or `-cpu MODEL,NAME=off`. The shorter spellings
`-cpu MODEL,+NAME` and `-cpu MODEL,-NAME` also work. For example,
`-cpu Haswell,aes=off` disables AES on an x86 CPU. Numbers next to a model
refer to shared notes in the Limitations section. The loader and `info cpu` use the
same feature enumeration to obtain `AT_HWCAP` and `AT_HWCAP2`. The two x86
targets share [CPUID feature words](../target/i386/cpu-features.h) between
model selection, instruction checks and guest CPUID queries.
Use `-icount 0 -cpu help` to see features that depend on the instruction-counted
clock. The help lists the default CPU separately from the baseline used for
extension comparisons.

```sh
build/aemu-system-aarch64 -cpu help
build/aemu-x86_64 -cpu help
build/aemu-system-riscv64 -cpu help
```

CPU presets select the implemented capabilities closest to their named target.
Both x86 targets share eight Intel presets in Linux-user and system mode.
The x86_64 target also provides the four generic ISA levels. Each Intel
entry in `-cpu help` shows the highest complete level and lists only
extensions beyond it. On i386 the level describes the corresponding
32-bit subset. `info cpu` lists all effective features, including overrides.
The presets model a single CPU. System MSR coverage is partial and VMX
is unavailable.

On both x86 targets, CPUID leaves `0x80000002` through `0x80000004`
provide the 48-byte processor brand. In system mode, Linux displays it
in `/proc/cpuinfo`.
For example, `-cpu Skylake-Server` reports `Intel Xeon Processor (Skylake)`.
The generic ISA levels, `i686` and `max` identify themselves as AEMU virtual
CPUs. Feature overrides preserve the preset's name. Check CPUID feature
bits to determine which instructions are available.

Inside an x86 Linux guest, use `gcc -march=native -Q --help=target` to see
the options GCC selects for the emulated CPU. Omitting `-march=native`
shows the compiler's defaults. In Linux-user mode, tools that read
`/proc/cpuinfo` can see host information. Use an explicit compiler target
when the tool depends on that file for CPU detection.

| Intel preset | ISA level | Selected capabilities |
|---|---|---|
| `Nocona` | v1 | Intel 64 Xeon E0 with SSE3 and, on x86_64, CX16 |
| `Penryn` | v1 | SSSE3 and SSE4.1, without SSE4.2 or POPCNT |
| `Nehalem` | v2 | SSE4.2 and POPCNT |
| `IvyBridge` | v2 | AES, PCLMULQDQ, XSAVE, AVX and F16C, without FMA or AVX2 |
| `Haswell` | v3 | AVX2, BMI1/2, FMA, LZCNT and MOVBE |
| `Skylake-Client` | v3 | ADX, RDSEED, CLFLUSHOPT, XSAVEC and XGETBV with ECX=1 |
| `Skylake-Server` | v4 | AVX-512F/CD/DQ/BW/VL and CLWB |
| `DiamondRapids` | v4 | AVX10.2, AVX-512 FP16/BF16 and AVX-VNNI, plus APX and AMX on x86_64 |

The [ISA level requirements](../target/i386/target.c) classify each feature
set. Execution tests individual capabilities. For example, IvyBridge
accepts 256-bit AVX floating-point addition and 128-bit VEX integer
addition, while 256-bit integer addition needs AVX2. An OS must enable
the matching register state before executing AVX or AVX-512 code.

Nocona uses the E0 signature 0x0f41 from the
[Intel Xeon specification update](https://www.intel.com.tw/content/dam/www/public/us/en/documents/specification-updates/xeon-with-800-mhz-system-bus-specification-update.pdf#page=8).
The other Intel signatures follow the
[QEMU x86 models](https://github.com/qemu/qemu/blob/20c0565dea3cafee2ac9f1e9e28b4ee2b1df7746/target/i386/cpu.c).
The [Bochs Intel definitions](https://github.com/bochs-emu/Bochs/tree/6433960d02bedd9717c6db8fbf008ca92b1915b8/bochs/cpu/cpudb/intel)
also served as a reference. DiamondRapids represents the instruction
subset AEMU implements from the QEMU model.

FSGSBASE is available on the x86_64 IvyBridge and later presets. System `max`
offers SMAP on both targets and five-level paging (LA57) on x86-64. The x86-64
Linux-user `max` also reports a 57-bit linear address width. Its guest mappings
use the host kernel’s available user address range. Protected-mode i386 supports
VM86 entry and interrupt return. The i386 Linux-user ABI implements vm86 and vm86old.

Named AArch64 presets report their own MIDR, cache geometry and device-tree
compatible string. Linux-user and system mode use the same model to select
instructions. Linux can discover SVE through HWCAP and the architectural ID
registers. Linux-user `prctl(PR_SVE_SET_VL)` returns the effective length.
At EL1, `ZCR_EL1.LEN` reads back the request and `RDVL` reports the effective
length in bytes, limited by the CPU model.

| AArch64 preset | Selected capabilities | SVE vector lengths |
| --- | --- | --- |
| `cortex-a53`, `cortex-a57`, `cortex-a72` | Armv8.0-A A64, CRC32 and crypto | — |
| `cortex-a55`, `cortex-a76`, `neoverse-n1` | LSE, FP16, RDM, LRCPC, DotProd and DC CVAP | — |
| `neoverse-v1` | SVE with vector BF16 and I8MM, pointer authentication and RNG | 128 and 256 bits |
| `cortex-a710`, `neoverse-n2` | SVE2 with AES, PMULL, BitPerm, SHA3, BF16 and I8MM, pointer authentication and BTI. N2 also offers RNG. | 128 bits |
| `max-v8` | Implemented Armv8-A extensions including SVE, BF16 and matrix multiply | 128–2048 bits in 128-bit steps |
| `max-v9`, `max` | Adds SVE2, SME2, FP8, LUT and CMPBR | 128–2048 bits in 128-bit steps |

The [Arm CPU catalog](../target/arm/cpu-models.inc) follows the
[QEMU AArch64 profiles](https://github.com/qemu/qemu/blob/20c0565dea3cafee2ac9f1e9e28b4ee2b1df7746/target/arm/tcg/cpu64.c)
within AEMU's implemented instruction set. The `max` preset currently uses
the `max-v9` profile. Checkpoints retain the selected name. V1, A710 and
N2 use implementation-defined pointer authentication. The three `max`
presets use QARMA5. The modeled MTE instructions use zero allocation tags.
EL2 virtualization, TrustZone and allocation tag checking are unavailable.

Use `sve`, `sme`, `pauth` and `bti` to switch features supported by a preset.
Each unit of `sve-max-vq` or `sme-max-vq` is 128 bits. AEMU accepts a cap
supported by the selected model, including on named cores. SME supports
1, 2, 4, 8 or 16 quads. A 128-bit SVE cap also removes F64MM.
The guest can still select a shorter supported length. The cap and the
current length are saved separately.

```sh
build/aemu-aarch64 -cpu max-v8,sve-max-vq=4 ./program
build/aemu-aarch64 -cpu max-v9,sve-max-vq=4,sme-max-vq=2 ./program
build/aemu-system-aarch64 -cpu neoverse-n2,pauth=off,bti=off -kernel Image -initrd initrd.cpio
```

`rv64gc` selects the scalar RV64GC ISA in both modes. In system mode it also
keeps supervisor mode, the MMU, PMP and Zicntr for firmware and Linux boot.
`sifive-u54` offers RV64GC and counters, with Sv39, eight PMP regions and privileged ISA 1.10
on AEMU's system board. `rva22u64` is a scalar profile with Zba, Zbb, Zbs,
Zfhmin and 64-byte cache block operations. It exposes Zkt in Linux-user and
with the system instruction-counted clock (`-icount`).

`rva23u64` enables AEMU's RVA23U64 subset in both modes. CPU help lists
the V extension and the B extension with Zba, Zbb and Zbs relative to
the scalar `rv64gc` baseline.
In system mode every CPU preset publishes its enabled extensions in both
`riscv,isa` and `riscv,isa-extensions`, including command-line overrides.
Each enabled cache-block extension publishes its block size. Models with Zicbom
or Zicboz provide the environment configuration CSRs that firmware and Linux use
to enable the instructions.
The system preset supports Supm through Ssnpm. System `max` also implements
Smnpm and Smmpm, with 7- and 16-bit pointer masks. With the instruction-counted
clock (`-icount`), system `rva23u64` and `max` also publish Zkt and Zvkt in the
device tree. These guarantees apply to guest-visible instruction time.
Linux-user `rva23u64` reports Zkt and Zvkt and counts instructions for
`cycle`. Linux clocks follow host time unless you pass `-icount`.
`timerfd` always uses host descriptors. Linux-user `rva23u64` and `max`
both support Supm tagged addresses.

Linux discovers standard instruction extensions through x86 CPUID, AArch64 ID
registers, the RISC-V CPU device tree and LoongArch CPUCFG. Linux exposes many of
these results through ELF capabilities and, on RISC-V, `riscv_hwprobe`.
The listings describe AEMU's CPU configuration. Linux's own configuration and
firmware interfaces determine which capabilities appear in a guest.
Hardware identity also matters for errata and platform quirks, such as Arm's
MIDR-based workarounds and x86 vendor, family and model matching.

## Guest instruction sets

All five Linux-user targets deliver synchronous CPU faults to guest signal
handlers. Signal return restores the guest context, including enabled floating-point
and vector state. The i386 target also supports legacy signal frames.

Atomic instruction semantics are guaranteed within one emulated CPU, including
guest task switches on that CPU. The interpreter can perform a 128-bit compare
and swap in software when the host lacks the corresponding atomic instruction.

* **x86-64 and i386** default to `Haswell` in Linux-user and system mode.
  This selects the v3 instruction set on x86-64 and its 32-bit subset on
  i386. The preset also includes AES-NI, PCLMULQDQ and XSAVEOPT.
  Use `-cpu i686` for the i386 baseline. On x86-64,
  `-cpu x86-64-v1` selects the baseline with x87, MMX,
  SSE and SSE2. `-cpu x86-64-v2` adds SSE3, SSSE3, SSE4.1, SSE4.2, POPCNT,
  CMPXCHG16B and LAHF/SAHF in long mode. `-cpu x86-64-v3` also enables
  AVX, AVX2, BMI1, BMI2, F16C, FMA, LZCNT, MOVBE and XSAVE/XRSTOR.
  `-cpu x86-64-v4` adds AVX-512F, AVX-512DQ, AVX-512CD, AVX-512BW and AVX-512VL.
  In Linux user mode AEMU enables the selected model's vector state at startup.
  In system mode the guest enables it through CR4.OSXSAVE and XCR0.
  System checkpoints include the CPU model, XCR0, vector registers and opmasks.
  Both x86-64 modes accept AES-NI and PCLMULQDQ overrides, for example
  `-cpu x86-64-v3,+aes,+pclmulqdq`.
  The interpreter shares its SoftFloat and legacy x86 floating-point
  implementation with i386.
  Both x86 executables accept `-cpu max` in both execution modes. In Linux user mode it enables
  the implemented SSE4, AVX2 and BMI extensions for 32-bit guests as well
  as ADX, SSE4a, AES-NI, GFNI, VAES, PCLMULQDQ, VPCLMULQDQ, AVX-VNNI,
  AVX-VNNI-INT8, AVX-VNNI-INT16, AVX-IFMA, AVX-NE-CONVERT, SHA-NI, SHA512,
  SM3, SM4, RDRAND,
  RDSEED, 3DNow!, XSAVEOPT, XSAVEC, MOVDIRI, MOVDIR64B, RAO-INT, CLDEMOTE, SERIALIZE,
  WAITPKG,
  XGETBV with ECX=1, RDTSCP, RDPID,
  CLFLUSHOPT and CLWB in both ABIs. The 64-bit executable also enables
  AVX-512, AVX10.2, FSGSBASE, CMPccXADD, MOVRS and APX with this model. The AVX-512 extensions
  beyond the v4 baseline include IFMA, VBMI, VBMI2, VNNI, BITALG, VPOPCNTDQ and
  VP2INTERSECT, BF16 and FP16, with EVEX forms of GFNI, VAES and VPCLMULQDQ also available.
  Enable individual extensions on either x86-64 executable with
  `-cpu x86-64-v4,+avx512vnni,+vaes`. Enable an AVX10 profile with
  `-cpu x86-64-v4,+avx10.1` or `-cpu x86-64-v4,+avx10.2`.
  Add `+avx10-bmm` to an AVX10 profile for bit matrix multiplication and
  per-byte bit reversal. The Linux-user `max` model includes it.
  Add `+avx10-v2-aux` to an AVX10 profile for FP4, FP6 and FP8 conversions,
  symmetric signed narrowing and packed byte extraction.
  The x86-64 Linux-user `max` model enables AMX-TILE (palette 1), AMX-INT8,
  AMX-BF16, AMX-FP16, AMX-COMPLEX, AMX-FP8, AMX-MOVRS and AMX-AVX512. Enable an AMX
  extension with a CPU option such as `-cpu x86-64-v3,+amx-fp16` in
  either execution mode. Each extension enables AMX-TILE. Enable
  the tile instructions on their own with `+amx-tile`, or disable AMX
  entirely with `-amx-tile`. Linux-user programs request tile-data access with
  `arch_prctl(ARCH_REQ_XCOMP_PERM, 18)`. The minimum alternate signal stack
  size for AMX is available through `AT_MINSIGSTKSZ`. System checkpoints
  preserve the tile configuration, tile data and XFD MSRs.
  `+amx-avx512` requires an AVX-512 CPU model, such as `x86-64-v4`, and adds
  row moves and conversions from a tile register into a ZMM register.
  Enable ACE v1 with `-cpu x86-64-v4,+avx10.2,+avx10-v2-aux,+ace` in either
  mode. The Linux-user `max` model includes ACE v1 and AVX10 V2 AUX. ACE
  adds palette 2, block-scale registers and tile outer products. System
  guests enable SCALEDATA in XCR0 bit 20. Linux-user guests obtain access to
  both tile data and scale data through the tile-data permission request.
  Signal frames and system checkpoints preserve both components.
  The x86-64 CPU options `+fsgsbase`, `+rdpid` and `+rdtscp` also work on
  system CPU models. RDPID and RDTSCP read the guest's IA32_TSC_AUX value
  in system mode.
  Enable protection keys with `-cpu x86-64-v3,+pku` in either mode.
  The Linux-user `max` model includes PKU. Linux-user supports `pkey_alloc`,
  `pkey_mprotect` and `pkey_free` and delivers `SIGSEGV` with `SEGV_PKUERR`
  when a protection key blocks access. The signal frame preserves PKRU.
  `-cpu x86-64-v1,+user-msr` exposes URDMSR and UWRMSR. System guests enable
  them through `IA32_USER_MSR_CTL` and select accessible registers with the
  read and write bitmaps. Linux-user leaves this control disabled at launch.
  Enable Intel MPX with `-cpu x86-64-v3,+mpx` in system or Linux-user mode,
  or `-cpu max,+mpx` for i386 Linux-user. Use `-cpu max,-apx,+mpx` on the
  x86-64 Linux-user `max` model because APX and MPX share an XSAVE offset.
  `-cpu x86-64-v3,+uintr` exposes user interrupts and their XSAVES/XRSTORS
  component. System guests configure the target table, posted-interrupt
  descriptor and handler through the UINTR MSRs. The single-vCPU PC can
  deliver notifications sent to its own APIC ID. Linux-user leaves
  `CR4.UINTR` disabled at launch.
  `-cpu x86-64-v3,+ibt` exposes CET indirect branch tracking. System guests
  enable it through `CR4.CET` and `IA32_U_CET` or `IA32_S_CET`.
  `-cpu x86-64-v3,+shstk` exposes CET shadow stacks. Linux-user implements
  `map_shadow_stack` and the `ARCH_SHSTK_*` controls, and preserves the
  shadow stack across signal delivery and return.
  Both x86-64 modes accept `+cmpccxadd`, `+rdrand`, `+rdseed`, `+adx`,
  `+sha-ni`, `+clflushopt` and `+clwb`. RDRAND and RDSEED use the host
  kernel's entropy source. RDPMC checks CR4.PCE and the legacy counter index.
  The machine has no performance event source, so supported counters read zero.
  The i386 Linux-user `max` model and x86-64 compatibility mode support
  AVX-512 and AVX10.2 using eight vector registers. IvyBridge and later Intel
  presets enable XSAVEOPT, as does `max`. Use `+xsaveopt` to add it to
  `x86-64-v3` or `x86-64-v4`.
  The i386 auxiliary vector reports `AT_MINSIGSTKSZ` for its available XSAVE
  state. The x86 Linux-user ABIs implement `modify_ldt` for programs that load
  local segment descriptors or enter 16-bit code.
  APX also supports the EVEX forms of AMX tile loads and stores
  with extended general-purpose registers in memory addresses.
  WAITPKG instructions check their operands and complete without entering a
  processor power-saving state.
  APX includes REX2, integer
  instructions with a separate destination or suppressed flag writes,
  conditional operations, paired stack operations and XSAVE for
  `r16` through `r31`. The x86-64 interpreter reports APX-F and its extended
  register state through CPUID and XGETBV. Use `-cpu x86-64-v3,+apx` to
  enable APX in system mode or `-cpu max,-apx` to disable it in Linux-user.
  In both x86 Linux-user ABIs, memory XCHG and LOCK instructions use host
  atomics for naturally aligned operands. Unaligned operands use an enclosing
  8-byte or 16-byte atomic when available. Operands that span such a unit
  use a path serialized within the guest interpreter.
* **AArch64** implements A64 with FP and Advanced SIMD. Both modes offer
  `cortex-a53`, `cortex-a57` and `cortex-a72`, with Armv8.0-A integer, FP,
  Advanced SIMD, CRC and cryptographic instructions. The system default is
  `neoverse-n2`, with LSE, FP16, BF16, RDM, DotProd, LRCPC2, RNDR/RNDRRS,
  pointer authentication, BTI, PAN, UAO and 128-bit SVE2.
  System `-cpu max` also provides CSSC, CMPBR, MOPS, FP8 and SME2. The stage-1 MMU
  accepts 4, 16 and 64 KiB granules. The guest kernel discovers these through the CPU ID
  registers. Linux user mode defaults to `max`, which enables AEMU's
  implemented EL0 extensions, including AdvSIMD cryptography, FP16, BF16,
  complex arithmetic, dot products,
  integer matrix multiply, FP8 conversion and arithmetic, LRCPC, MOPS and
  the scalar CRC, FLAGM, CSSC and CMPBR extensions. The Linux auxiliary vector
  and EL0 CPU ID reads report
  available extensions. Both modes enable SVE and SME on `max`. In system mode,
  EL1 uses CPACR_EL1 for access control and ZCR_EL1 and SMCR_EL1 for vector lengths.
  Use `-cpu max,-sve` or `-cpu max,-sme` to disable each extension. SVE
  includes predicate counters, iteration and partitioning,
  integer and floating-point arithmetic, integer dot products and matrix
  multiply-accumulate, saturating, widening and narrowing integer arithmetic,
  integer and floating-point complex arithmetic, pairwise operations,
  polynomial multiply, scalar and quadword reductions, precision conversions,
  FP16 and BF16 widening arithmetic,
  non-widening BF16 arithmetic, and FP8 conversions, dot products and
  multiply-accumulate. It includes the FEXPA, FTSSEL and FTMAD math primitives,
  vector permutations, immediate-index table lookup, match and histogram
  instructions, contiguous and interleaved loads and stores, and gather and
  scatter. SVE2.1 contiguous loads and stores can use a predicate counter
  across two or four consecutive vectors.
  On Linux-user `max`, SVE starts at 512 bits and Linux `prctl` selects a length from 128 to 2048
  bits in 128-bit increments. SME starts at a separate streaming vector
  length of 256 bits and supports 128, 256, 512, 1024 and 2048 bits.
  FA64 requires both SVE and SME. SME covers `SMSTART`
  and `SMSTOP`, ZA rows and tile slices, ZT0 operations, and strided vector
  loads and stores. SME2 supports arithmetic, permutations, predicate
  selection and precision conversions on vector groups. ZA supports integer
  and floating-point outer products, including MOP4 quarter-tile and TMOP
  sparse operations. ZA also supports fused multiply-accumulate and dot
  products, including FP8 vertical dot products.
  At a Linux-user system call, streaming mode stops and ZA stays enabled if
  it was enabled at entry.
  The CPU advertises SVE2.2 and SME2.2 and their implemented optional features.
  SVE supports AES, indexed AES2, SM4 and the SHA-3 rotation instruction.
  The AES operations also run in streaming SVE.
  Linux-user supports address and generic pointer authentication with per-process keys,
  including the Linux PAC key reset and enable controls. BTI uses guarded code
  pages in both modes. Linux-user GCS covers protected calls and returns, stack
  switching, guarded stores, signal frames and Linux shadow-stack controls.
  The max model implements the EL0 MTE instructions
  (ID_AA64PFR1_EL1.MTE = 1). Allocation tags read as zero at this level.
* **LoongArch64** defaults to `la664` in both modes. This LA v1.1 model
  includes LSX/LASX, reciprocal estimates, byte/halfword atomics,
  compare-and-swap and paired conditional stores. Use `-cpu la464` for
  the LA v1.0 model. Linux-user atomics use host compare-and-swap when
  available. The [LoongArch comparison tests](../tests/tcg/loongarch64/control.py)
  use [QEMU](https://github.com/qemu/qemu/tree/20c0565dea3cafee2ac9f1e9e28b4ee2b1df7746/target/loongarch)
  as a reference. AEMU gives LA664 its own processor ID in `CPUCFG.0`
  so that native GCC can distinguish the two cores.
* **RISC-V** defaults to `rva23u64` in both modes. Use `-cpu rv64gc` for
  the scalar baseline. Other presets include `sifive-u54`, `rva22u64` and `max`.
  The system `max` enables optional atomics (Zacas and Zabha), floating-point
  and vector crypto extensions, Svnapot, Svinval, and the hart-local Sstc supervisor
  timer. H enables VS-mode execution, two-stage translation and virtual timer
  interrupts. Both modes offer Zicfilp and Zicfiss control-flow instructions
  and Ztso memory ordering on `max`. Both accept Zcmp/Zcmt in place of Zcd,
  and Zfinx/Zdinx/Zhinx/Zhinxmin in place of the separate floating-point
  register file. For example, `-cpu max,+zcmp,+zcmt,+zdinx,+zhinx` enables
  both alternatives. With Zfinx the preset clears the F, D and V bits in MISA.
  In both modes `max` enables Zama16b, Zkr and Zvfbfa. Experimental Zvabd
  requires an explicit `+zvabd`.
  See the RISC-V section below for extension selection, vector dimensions,
  timing and Linux interfaces.
  In system mode the board builds the device tree ISA string from the reset
  CPU configuration, including the V extension on `rva23u64`. Use `-cpu rva23u64,+zbc` to
  enable carry-less multiply, or add any of `zbkb`, `zbkc`, `zbkx`,
  `zknd`, `zkne`, `zknh`, `zksed` and `zksh` as separate features.

## RISC-V user-mode profile

Build with `make -C build -j8 aemu-riscv64` and run
`build/aemu-riscv64 program [args...]` to use the default `rva23u64`
profile. The single-hart model defaults to 128-bit vector registers and implements a 64-bit maximum
element width, 64-byte cache blocks and 64-byte aligned reservation sets.
Use `-cpu max,vlen=256` or `-cpu rva23u64,vlen=256` to select 256-bit vector
registers. Both system and Linux-user accept VLEN values of 128, 256, 512 and
1024 bits and share the RVV policy properties described below. System checkpoints
restore these settings with the vector registers. Linux programs
can query ISA extensions with `riscv_hwprobe` and request PMLEN 7 or 16
using `prctl(PR_SET_TAGGED_ADDR_CTRL, ...)`.

The optional `-cpu max` preset enables Zbc, Zbkb, Zbkc, Zbkx, Zknd,
Zkne, Zknh, Zksed, Zksh, Zvbc, Zvkg, Zvkned, Zvknha, Zvknhb, Zvksed, Zvksh,
Zabha, Zalasr, Zfh, Zvfh, Zfbfmin, Zvfbfmin, Zvfbfwma, Zvfbfa and Zkr.
Zvfbfa selects BF16 arithmetic with the alternate format bit in vector type.
The RVA23U64 profile
can opt into these extensions individually, for example with
`-cpu rva23u64,+zbc,+zvbc`. Use a minus sign to disable an extension,
for example `-cpu max,-zalasr`.
`WRS.NTO` and `WRS.STO` complete immediately and clear the LR reservation.
Use `-cpu max,-zawrs` to disable them.
`max` enables Zama16b for word and doubleword AMOs whose operands fit inside
one naturally aligned 16-byte block. Use `-cpu max,-zama16b` to require natural
alignment for these AMOs, or `-cpu rva23u64,+zama16b` to enable them in the profile.
`-cpu max,-zicclsm` requires natural alignment for ordinary scalar and vector
memory accesses and reports misaligned addresses with `SIGBUS`.
Use the `rvv_ta_all_1s=on` and `rvv_ma_all_1s=on` CPU properties to fill
agnostic tail and masked-off elements with all ones. The `rvv_vl_half_avl=on`
property selects half the requested AVL rounded up when `VLMAX < AVL < 2*VLMAX`.
`rvv_vsetvl_x0_vill=on` sets `vill` when `vsetvl` or `vsetvli` with both
register operands `x0` would change `vl`. All four properties default to `off`.
Use `-cpu max,+zcmp,+zcmt` for the compressed stack and jump table
instructions. Enabling either extension disables Zcd because the
instruction encodings overlap.
Use `-cpu max` or `-cpu rva23u64,+zacas` for Zacas.
Use `-cpu max,+zfinx` to execute single-precision floating-point instructions
with integer registers. Zdinx, Zhinxmin and Zhinx also select this register
file and add double precision, half-precision conversions and full half
precision respectively. This mode disables F, D and V.
Use `-cpu max,+zvabd` to enable the experimental vector absolute-difference
instructions.
Vendor-specific instruction encodings raise an illegal-instruction exception.

In Linux-user mode, `rva22u64` and `rva23u64` advance `cycle` by one per
retired instruction by default. The `time` CSR tracks `CLOCK_MONOTONIC`.
An explicit `-icount` sets the rate for both counters and the Linux clock.
Zkt and Zvkt describe instruction latency in this model. Host execution
time depends on the host CPU, the interpreter and the guest operands.

The environment checks require a RISC-V cross GCC. The vector differential
test also uses Spike's `riscv/encoding.h` and a `qemu-riscv64` that supports
`-cpu rva23u64`. Pass `--agnostic` to `tests/tcg/riscv64/vector.py` to
exercise all four tail and mask policy combinations.

```sh
python3 tests/tcg/riscv64/profile-env.py build/aemu-riscv64
python3 tests/tcg/riscv64/vector.py build/aemu-riscv64 "$SPIKE_SRC/riscv/encoding.h" \
    --qemu "$QEMU_BUILD/qemu-riscv64"
```
