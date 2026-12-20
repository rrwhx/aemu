# Differential instruction tests

Run these commands from the repository root after [building AEMU](../../README.md#build).
For target features and known limits see the [CPU guide](../../docs/cpu-models.md).

Run the shared suite against a local QEMU checkout. The default covers all
five Linux-user targets. The x86 family runs the same cases for i386 and
x86_64. Use `--family` to limit a run, or `--extended` to include system
exceptions, vector state, and the additional control and fault probes.

```sh
python3 tests/tcg/check.py --build-dir build --qemu-src "$QEMU_SRC" --qemu-build "$QEMU_BUILD"
python3 tests/tcg/check.py --qemu-src "$QEMU_SRC" --extended \
    --spike-encoding "$SPIKE_SRC/riscv/encoding.h"
```

The second command uses the default QEMU build directory `$QEMU_SRC/build`.
The optional Spike header supplies independent scalar and vector encodings.
Bochs AMX and AVX-512 checks use the same reference launcher and retain
their separate CPU models and result rules.

`tests/tcg/common/` shares guest compiler selection, assembly, execution,
record checks and failure capture. Architecture tests describe the inputs
and any architecturally undefined result bits. Each run gets a separate
directory under the system temporary directory. Set `AEMU_TCG_WORK` to
choose another parent directory. Successful runs remove their files.
On failure the runner prints the directory it kept. Run `sh rerun.sh`
from that directory to retry the original suite. For a paired binary
comparison, `sh NAME.replay.sh` repeats the two emulator commands with the
saved guest and rewrites the raw transcripts. Run
`python3 tests/tcg/test_common.py` to check the runner itself.

Individual suites are also available.

```sh
for suite in register-diff memory-diff control; do
    python3 "tests/tcg/loongarch64/$suite.py" "$QEMU_SRC" "$QEMU_BUILD/qemu-loongarch64" build/aemu-loongarch64
done
python3 tests/tcg/loongarch64/system-state.py build/aemu-system-loongarch64 "$QEMU_BUILD/qemu-system-loongarch64"
bash tests/tcg/x86_64/check.sh "$QEMU_SRC" build/aemu-x86_64 build/isa/x86-v1
bash tests/tcg/x86_64/v3.sh "$QEMU_SRC" "$QEMU_BUILD/qemu-x86_64" build/aemu-x86_64 build/isa/x86-v3
bash tests/tcg/x86_64/max.sh "$QEMU_BUILD" build build/isa/x86-max
python3 tests/tcg/x86_64/crypto-diff.py build "$QEMU_BUILD"
python3 tests/tcg/x86_64/3dnow-diff.py build "$QEMU_BUILD"
python3 tests/tcg/x86_64/apx-diff.py build/aemu-x86_64 --qemu "$QEMU_BUILD/qemu-x86_64"
bash tests/tcg/x86_64/system.sh "$LINUX_SRC" build/linux-smoke/x86_64 build/aemu-system-x86_64 build/isa/x86-system
python3 tests/tcg/aarch64/encoding-sweep.py build/aemu-aarch64 "$QEMU_SRC" --qemu "$QEMU_BUILD/qemu-aarch64"
python3 tests/tcg/aarch64/encoding-sweep.py build/aemu-aarch64 "$QEMU_SRC" --qemu "$QEMU_BUILD/qemu-aarch64" --cpu max --report-missing
python3 tests/tcg/aarch64/extension-diff.py build/aemu-aarch64 --qemu "$QEMU_BUILD/qemu-aarch64"
python3 tests/tcg/aarch64/sve-diff.py build/aemu-aarch64 --qemu "$QEMU_BUILD/qemu-aarch64"
python3 tests/tcg/aarch64/sme-diff.py build/aemu-aarch64 --qemu "$QEMU_BUILD/qemu-aarch64"
tests/tcg/riscv64/scalar-suite.sh "$RISCV_TESTS" build/aemu-riscv64 build/isa/riscv64
python3 tests/tcg/riscv64/scalar-diff.py build/aemu-riscv64 "$SPIKE_SRC/riscv/encoding.h" --qemu "$QEMU_BUILD/qemu-riscv64"
python3 tests/tcg/riscv64/extension-diff.py build/aemu-riscv64 "$QEMU_BUILD/qemu-riscv64" --vector-sweep
```

The LoongArch memory and RISC-V extension suites also accept `--shared-atomics`
for testing the host hardware path with independent emulator processes.
