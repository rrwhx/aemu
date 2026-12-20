# QEMU-derived files

This page lists AEMU files that contain code, decode tables or helper
definitions imported or adapted from QEMU. It complements the
[machine-readable source manifest](../scripts/qemu-sources.json), which
records checksums for the files imported at one pinned QEMU revision.

Last reviewed: 2026-12-20 against QEMU
`20c0565dea3cafee2ac9f1e9e28b4ee2b1df7746` (v11.2.0-rc4).

Avoid modifying an upstream-identical file in place unless necessary. If an
import must be adapted, record the local checksum in the manifest (or explain
the different upstream revision here), and update this list when adding
another derived file.

## Checksummed imports

`python3 scripts/check-qemu-sources.py` verifies the 39 entries in
[`scripts/qemu-sources.json`](../scripts/qemu-sources.json). Pass
`--qemu-src /path/to/qemu` to verify the recorded upstream checksums as well.

### Unmodified upstream files (36)

Paths in parentheses differ from the QEMU path.

- `fpu/softfloat-parts-addsub.c.inc`
- `fpu/softfloat-specialize.c.inc`
- `fpu/softfloat.c`
- `include/exec/memop.h`
- `include/exec/memopidx.h`
- `include/fpu/softfloat-helpers.h`
- `include/fpu/softfloat-macros.h`
- `include/fpu/softfloat-parts.h`
- `include/fpu/softfloat-types.h`
- `include/hw/core/registerfields.h`
- `include/qemu/atomic.h`
- `include/qemu/bitops.h`
- `include/qemu/compiler.h`
- `include/qemu/host-utils.h`
- `include/qemu/int128.h`
- `include/qemu/queue.h`
- `include/qemu/xxhash.h`
- `include/tcg/debug-assert.h`
- `include/tcg/tcg-gvec-desc.h`
- `scripts/decodetree.py`
- `target/arm/COPYING.LIB` (QEMU `COPYING.LIB`)
- `target/arm/a64.decode` (QEMU `target/arm/tcg/a64.decode`)
- `target/arm/sme-fa64.decode` (QEMU `target/arm/tcg/sme-fa64.decode`)
- `target/loongarch/cpu-csr.h`
- `target/loongarch/insns.decode`
- `target/loongarch/interp/vec_helper.c` (QEMU `target/loongarch/tcg/vec_helper.c`)
- `target/loongarch/vec.h`
- `target/riscv/cpu-param.h`
- `target/riscv/cpu_user.h`
- `target/riscv/insn16.decode`
- `target/riscv/insn32.decode`
- `target/riscv/instmap.h`
- `target/riscv/interp/vector_internals.c` (QEMU `target/riscv/tcg/vector_internals.c`)
- `target/riscv/interp/vector_internals.h` (QEMU `target/riscv/tcg/vector_internals.h`)
- `util/host-utils.c`
- `util/int128.c`

### Locally adapted files (3)

The manifest stores both the first imported upstream checksum (`sha256`) and
the current local checksum (`local_sha256`).

- `fpu/softfloat-parts.c.inc`
- `include/fpu/softfloat.h` — unsigned sign-bit mask and reciprocal square
  root table seed changes described in [README](../README.md).
- `target/riscv/interp/fpu_helper.c` — keeps `mstatus.FS` clear when a
  Zfinx instruction sets a floating-point exception flag.

## QEMU-derived files outside the manifest

These files contain QEMU-derived code or data but are not checksummed by
`qemu-sources.json`. Some retain an upstream copyright/license notice; others
were imported before or after the manifest was created and carry only AEMU's
SPDX notice. Check the listed files carefully before changing their behavior.

### Common headers and helpers

| File | Provenance |
| --- | --- |
| `include/qemu/bswap.h` | QEMU byte-swap helpers, locally trimmed. |
| `include/qemu/fifo8.h` | QEMU FIFO API, locally trimmed. |
| `util/fifo8.c` | QEMU FIFO implementation; retains the Peter Crosthwaite GPL notice. |
| `include/exec/helper-proto.h` | QEMU helper-prototype macro subset; locally reduced. |
| `include/qemu/osdep.h` | QEMU OS-dependency header, locally trimmed; retains the GPL-2.0-or-later notice. Uses AEMU’s Linux host configuration without asserting a TCG build. |
| `include/qemu/crc32.h` | QEMU CRC32 API, extended with Castagnoli helpers. |
| `util/crc32.c` | QEMU CRC32 lookup-table layout (QEMU commit `1d2276997e`); AEMU adds the Castagnoli table. Currently SPDX-only. |
| `include/tcg/tcg.h` | QEMU TCG header subset; retains the Fabrice Bellard MIT notice. |
| `accel/tcg/tcg-op-gvec.c` | QEMU generic vector expansion helpers, adapted; retains the Linaro LGPL notice. |
| `accel/tcg/tcg-runtime-gvec.c` | QEMU vector runtime helpers, adapted; retains the Linaro LGPL notice. |

### Devices

| File | Provenance |
| --- | --- |
| `hw/char/serial.c` | QEMU 16550A UART with FIFO timeout in machine ticks from the board input clock. Includes the timer interface directly. Retains the Bellard/Citrix MIT notice. |
| `include/hw/char/serial.h` | QEMU 16550A UART header, adapted to the AEMU serial API. |
| `hw/intc/riscv-plic.c` | QEMU RISC-V PLIC model, adapted; retains the Bellard/Citrix MIT notice. |

### Arm

| File | Provenance |
| --- | --- |
| `target/arm/interp/crypto-insns.c` | SHA and SM3/SM4 rounds adapted from QEMU `crypto_helper.c`; retains the Linaro LGPL notice. |
| `target/arm/interp/estimate.c` | Baseline estimate precision from QEMU `target/arm/tcg/vfp_helper.c`; retains the Bellard LGPL notice. |
| `target/arm/interp/pauth.c` | Adapted from QEMU `target/arm/tcg/pauth_helper.c`; retains the Linaro LGPL notice. Selects Linux-user pointer handling at compile time. |
| `target/arm/sme.decode` | SME encodings from QEMU `target/arm/tcg/sme.decode` and `sve.decode`. |
| `target/arm/sve.decode` | SVE encodings from QEMU `target/arm/tcg/sve.decode`. |

### x86

| File | Provenance |
| --- | --- |
| `target/i386/interp/x87-math.c` | x87 numerical helpers adapted from QEMU 11.0.1 `target/i386/tcg/fpu_helper.c` (`6e9a825c1d4e`); retains the Bellard LGPL notice. |
| `target/i386/interp/sse2.c` | Legacy 0F encoding table from QEMU `tests/tcg/i386/x86.csv`. |

### LoongArch

The AEMU machine-mode accessor lives in `internals.h` so users of the CPU
register definitions can compile without the board layout.

| File | Provenance |
| --- | --- |
| `target/loongarch/cpu.h` | QEMU LoongArch CPU definitions, adapted; retains the Loongson GPL notice. Exposes the interpreter privilege level and keeps common counters in the runtime. |
| `target/loongarch/cpu_helper.c` | QEMU LoongArch CPU helpers, adapted; retains the Loongson GPL notice. |
| `target/loongarch/internals.h` | QEMU LoongArch internal declarations, adapted; retains the Loongson GPL notice. Declares the floating-point reset helpers in every interpreter build. |
| `target/loongarch/interp/fpu_helper.c` | QEMU LoongArch floating-point helpers, adapted; retains the Loongson GPL notice. |
| `target/loongarch/interp/lbt_helper.c` | QEMU LoongArch binary-translation helpers, adapted; retains the Loongson GPL notice. |
| `target/loongarch/interp/tlb_helper.c` | QEMU LoongArch TLB helpers, adapted; retains the Loongson GPL notice. |

### RISC-V

The adapted page walker and CSR implementation include the AEMU machine
definitions directly. The CPU header only needs a pointer to the machine.

| File | Provenance |
| --- | --- |
| `target/riscv/cpu.h` | QEMU RISC-V CPU definitions, adapted; retains the Loongson GPL notice. Exposes the interpreter privilege level and keeps common counters in the runtime. |
| `target/riscv/cpu_bits.h` | QEMU RISC-V ISA constants, locally trimmed. |
| `target/riscv/cpu_cfg.h` | QEMU RISC-V CPU configuration, adapted; retains the Sagar Karandikar/SiFive/PLCT GPL notice. |
| `target/riscv/cpu_helper.c` | QEMU RISC-V CPU helpers, adapted; retains the Sagar Karandikar/SiFive GPL notice. |
| `target/riscv/csr.c` | Adapted QEMU RISC-V CSRs. Like SIE, SIEH returns a value only on success. Retains the Sagar Karandikar/SiFive GPL notice. |
| `target/riscv/debug.h` | QEMU RISC-V native debug declarations, adapted; retains the Wind River GPL notice. |
| `target/riscv/internals.h` | QEMU RISC-V internal declarations, adapted; retains the T-Head GPL notice. |
| `target/riscv/pmp.c` | QEMU RISC-V PMP implementation, adapted; retains its GPL notice and authors. |
| `target/riscv/pmp.h` | QEMU RISC-V PMP header, adapted; retains its GPL notice. |
| `target/riscv/interp/compressed-insns.c` | Zcmp/Zcmt helpers based on QEMU RISC-V translation routines; retains the PLCT notice. |
| `target/riscv/interp/crypto-insns.c` | RISC-V scalar crypto helpers based on QEMU crypto translation routines; retains the upstream authors' notice. |
| `target/riscv/interp/fp-insns.c` | FLI encodings from QEMU `target/riscv/tcg/insn_trans/trans_rvzfa.c.inc`; retains the Christoph Müllner notice. |
| `target/riscv/interp/op_helper.c` | QEMU RISC-V emulation helpers, adapted; retains the Sagar Karandikar/SiFive/VRULL GPL notice. |
| `target/riscv/interp/vector-arith.c` | RVV element operations from QEMU 9.2, adapted; retains the T-Head GPL notice. |
| `target/riscv/interp/vector-bf16.c.inc` | BF16 vector operations from QEMU commit `ec751ce6a6f`; retains the T-Head GPL notice. |
| `target/riscv/interp/vector-checks.c` | QEMU RISC-V vector operand checks, adapted; retains the T-Head GPL notice. |
| `target/riscv/interp/vector-crypto.c` | RISC-V vector crypto helpers based on QEMU vcrypto helpers; retains the SiFive/Codethink notice. |
| `util/isa-crypto.c` | Cryptographic primitives based on QEMU RISC-V crypto helpers; retains the upstream authors' notice. |

## Boundary

Files that only refer to QEMU for a behavior or format comparison (for
example `hw/char/pl011.c` and `block/qcow2.c`) are not listed as derived unless
code or data was taken from QEMU. `include/qemu/units.h` is a Linux
`include/linux/sizes.h` header, and `include/linux/virtio_rtc.h` and
`linux-user/riscv/hwprobe.h` are Linux UAPI headers; they belong to the
third-party inventory in [third-party.md](third-party.md), not to this list.
