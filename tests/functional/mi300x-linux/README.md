# MI300X PCIe from Linux

Choose the test according to the interface under study.

* `MI300X_TEST=1` boots an unbound PCI function and submits machine code
  directly from Linux. This is a positive compute and PCI transport test.
* The [amdgpu and KFD probe](KFD.md) boots a different kernel with the
  upstream AMD driver and uses libhsakmt, libdrm, ROCr or HIP. These
  probes have separate success criteria. See the report for current limitations.
* The [freestanding PCI test](../mi300x/pci.h) also covers PM4, SDMA, GPU
  page tables, interrupts and fault recovery without Linux.

## Linked gfx942 kernels

Use a guest C compiler, the Linux 7.2.2 source tree, Clang with the AMDGPU
target and LLD. LLVM 21 was used for the tests. The GPU program needs no
ROCm device libraries. Clang and LLD are test inputs only. Configure
AEMU once from the source root before building the system emulator.

```bash
arch=x86_64
out=build/linux-mi300x/$arch
./configure
make -C build -j8 "aemu-system-$arch"
AMDGPU_CLANG=clang-21 AMDGPU_LLD=ld.lld-21 MI300X_TEST=1 \
    tests/functional/linux-boot/build.sh "$arch" "$LINUX_SRC" "$out"
run=(tests/functional/linux-boot/run.sh "$arch" "$out" "build/aemu-system-$arch")
MI300X_TEST=1 "${run[@]}"
MI300X_TEST=1 DETERMINISTIC=1 "${run[@]}"
```

The same commands work for i386, AArch64, LoongArch64 and RISC-V64
using the [standard guest toolchains and firmware](../../../README.md).
With an existing PCI-enabled kernel build, rebuild just the archive using

```bash
AMDGPU_CLANG=clang-21 AMDGPU_LLD=ld.lld-21 MI300X_TEST=1 \
    tests/functional/linux-boot/initrd.sh "$arch" "$LINUX_SRC" "$out" "$out/mi300x.cpio"
```

The script compiles [gemm.cl](gemm.cl) for `amdgcn-amd-amdhsa -mcpu=gfx942`
and links it with `ld.lld -shared`. The initrd carries this ELF code object
intact. [PID 1](init.c) checks PCI ID `1002:74a1` in the first slot, reads
the expansion ROM through sysfs, verifies its PCI and ATOM headers and
checksum, and maps BARs 0, 2 and 5. The test kernel must leave this device
unbound. The guest reads all 4096 configuration bytes and verifies the
serial number. It changes the VRAM bank, enters D3hot, verifies that the
BAR stops decoding, then checks that D0 restores access to the same bank.
It selects `flr` in Linux's `reset_method` and writes to `reset`. The
function returns to bank zero and Linux restores BARs and bus mastering.

PID 1 then loads the ELF segments into VRAM, handles relative relocations,
finds `gemm.kd` and `mfma.kd` in the dynamic symbol table and submits two
AQL packets with one doorbell. The loader is specific to these test objects.
The [AMDGPU ABI](https://llvm.org/docs/AMDGPUUsage.html) defines the
descriptors, entry offsets and register setup.

The first dispatch uses eight waves to multiply 8×8 by 8×64. The second
uses a single wave and a `v_mfma_f32_16x16x4_f32` instruction for a
16×4 by 4×16 product. Both decrement the same completion signal. The
guest checks the queue read pointer, signal and all 768 output words
against an independent integer reference. The runner requires the PCI,
PCI_LIFE, HSACO, GEMM and MFMA markers, `AEMU_INIT_OK`, orderly poweroff and exit
status zero. It writes the serial log to `$out/mi300x.log`.
