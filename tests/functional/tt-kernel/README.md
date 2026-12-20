# TT-Metalium device kernels through guest Linux

Boot a Linux guest on AEMU's `-device wormhole-pci` and use the upstream
`tt-kmd` driver to run two [TT-Metalium v0.84.0](https://github.com/tenstorrent/tt-metal/tree/v0.84.0)
examples on a single Wormhole B0 worker. The [host test](../tt-metal/README.md)
runs the original C++ programs and generates their device code. This test
uses a small C program as guest PID 1 to load that same firmware and those
kernels over PCIe. The guest needs only the driver and the compiled test.
The emulator build has no SDK or SFPI dependency.

## Reproduce

1. Prepare the [SDK](../tt-metal/README.md#prepare-a-local-sdk) and the
   [Linux 7.2.2 guest with tt-kmd](../wormhole-linux/README.md#reproduce).
   Keep the emulator, kernel build tree, exported headers and `tt-kmd`
   output. You can reuse these across runs.
2. In a fresh host build directory, run both programs with slow dispatch.
   The same JIT cache works for all five guest architectures.

```sh
sdk="$PWD/build/metalium-0.84.0"
python3 tests/functional/tt-metal/check.py --prefix "$sdk/usr" \
    --build-dir build/metalium-kernels --dispatch slow \
    --example eltwise_binary --example matmul_single_core
```

3. Build a separate initrd and run it with the kernel from step 1. Set
   `linux` to the source tree used to build this guest.

```sh
arch=aarch64
linux=/path/to/linux-7.2.2
out=build/linux-wormhole/$arch
(
    export WORMHOLE_TEST=1
    export WORMHOLE_KERNEL_CACHE="$PWD/build/metalium-kernels/cache/slow"
    export INITRD_FILE="$out/tt-kernel.cpio"
    tests/functional/linux-boot/initrd.sh "$arch" "$linux" "$out" "$INITRD_FILE"
    tests/functional/linux-boot/run.sh "$arch" "$out" build/aemu-system-"$arch"
    DETERMINISTIC=1 tests/functional/linux-boot/run.sh "$arch" "$out" build/aemu-system-"$arch"
)
```

Use the matching kernel and emulator for `i386`, `x86_64`, `loongarch64`
or `riscv64`. The [i386 TLB workaround](../wormhole-linux/README.md#coverage)
also applies here. The runner writes `$out/tt-kernel.log` on each run and
requires the PCI probe, firmware and both compute markers, `AEMU_INIT_OK`,
guest poweroff and a zero emulator exit status.

## Execution and checks

`pack.py` reads the ELF load segments of all five firmware images and both
sets of SFPI kernels. It selects the upstream example source paths in the
JIT-generated includes and rejects missing or ambiguous builds. To choose
one specific cache, point `WORMHOLE_KERNEL_CACHE` to the
`tt-metal-cache<hash>` directory containing `firmware` and `kernels`.
The transient header belongs to the initrd build. Its contents depend on
the v0.84.0 [memory map](https://github.com/tenstorrent/tt-metal/blob/v0.84.0/tt_metal/hw/inc/internal/tt-1xx/wormhole/dev_mem_map.h)
and [mailbox ABI](https://github.com/tenstorrent/tt-metal/blob/v0.84.0/tt_metal/hw/inc/hostdev/dev_msgs.h).

PID 1 maps the worker's L1 and control registers and six DRAM channels
through `/dev/tenstorrent/0`. It boots the firmware once and submits two
launches using the host dispatch mailbox. BRISC and NCRISC move tiles on
the two NoCs. The three TRISCs unpack, compute and pack. Both launches use
two-tile circular buffers and must return a completion signal.

- [eltwise_binary](https://github.com/tenstorrent/tt-metal/tree/v0.84.0/tt_metal/programming_examples/eltwise_binary)
  adds six 32×32 tiles with signed inputs. The guest checks all 6,144 BF16
  outputs.
- [matmul_single_core](https://github.com/tenstorrent/tt-metal/tree/v0.84.0/tt_metal/programming_examples/matmul/matmul_single_core)
  multiplies two 640×640 matrices. Each row of A selects two rows of B
  from separate reduction tiles with weights 1 and 2. The guest computes
  the expected result from the row indices and compares all 409,600 BF16
  values, including the four 16×16 faces of every tile.

Both inputs and expected results use exactly representable small integers.
Output buffers begin with a sentinel to catch missing writes.
