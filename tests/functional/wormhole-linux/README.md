# Wormhole B0 through the Linux Tenstorrent driver

This optional system test builds [tt-kmd](https://github.com/tenstorrent/tt-kmd/tree/fb2352eafac9a9dd92727397223c4e236077f55c)
from source for a Linux guest and loads the resulting module **inside that
guest**. AEMU itself needs neither a Tenstorrent device nor any Tenstorrent
binary. The test exercises the driver on one virtual chip. It does not run
the TT-Metal runtime. The optional [TT-Metalium device kernel test](../tt-kernel/README.md)
reuses this guest kernel and driver to execute two upstream SFPI workloads.

## Reproduce

Run from the AEMU repository root with an unpacked Linux 7.2.2 source tree,
a guest compiler and the kernel build tools listed in the
[Linux smoke tests](../../../README.md#reproduce-the-linux-and-coremark-checks).
The commands below pin the driver revision that identifies itself as
`v2.13.1-pre`. You can also point `TT_KMD` at a local checkout of that
revision. Run `./configure` once before building AEMU.

```sh
./configure
rev=fb2352eafac9a9dd92727397223c4e236077f55c
export TT_KMD="$PWD/build/tt-kmd-$rev"
mkdir -p "$TT_KMD"
curl -fL "https://codeload.github.com/tenstorrent/tt-kmd/tar.gz/$rev" -o "$TT_KMD/source.tar.gz"
echo "e41f46d3a815c81d01a721b09dda49abeb995110d701daaa04e79e88811773b8  $TT_KMD/source.tar.gz" | sha256sum -c -
tar -xzf "$TT_KMD/source.tar.gz" -C "$TT_KMD" --strip-components=1

arch=aarch64
out=build/linux-wormhole/$arch
make -C build -j8 aemu-system-"$arch"
export WORMHOLE_TEST=1
tests/functional/linux-boot/build.sh "$arch" /path/to/linux-7.2.2 "$out"
tests/functional/linux-boot/run.sh "$arch" "$out" build/aemu-system-"$arch"
DETERMINISTIC=1 tests/functional/linux-boot/run.sh "$arch" "$out" build/aemu-system-"$arch"
```

The same scripts support `i386`, `x86_64`, `loongarch64` and `riscv64`.
For RISC-V set `OPENSBI_BIN` to the guest's `fw_dynamic.bin` if it is
installed outside the default location. The build copies the driver sources
into `$out/tt-kmd` before invoking Kbuild. It compiles PID 1 against the
matching ioctl header and packs it with `tenstorrent.ko` in
`$out/wormhole.cpio`. The runner adds `-device wormhole-pci` and saves a
serial transcript in `$out/wormhole.log`.

## Coverage

- Probe the PCIe function, open `/dev/tenstorrent/0` and verify PCI and driver
  information and the three BAR sizes through ioctls.
- Submit and poll management messages, including an unknown command, through
  the ARC queue.
- Allocate and map two 1 MiB translation windows into the same Tensix tile.
- Transfer the shared [BRISC program](../accelerator/wormhole-kernel.h) to L1
  and back using the PCIe DMA engines. Verify the returned words and both
  in-memory completion notifications. Deliver a further completion to the
  Linux-programmed MSI address and verify the IRQ counter increased by one.
- Release BRISC and poll its mailbox. Read all 128 BF16 matrix results through
  the debug array. The autonomous device clock advances the workload.
- Require every stage marker, `AEMU_INIT_OK`, guest poweroff and exit status 0.

The four 64-bit guests use the driver’s `CONFIGURE_TLB`, `NOC_READ` and
`ALLOCATE_DMA_BUF` ioctls. On i386 the pinned driver uses a 32-bit
`1UL << 36` limit in its TLB validation, and several of its character-device
mmap offsets exceed the kernel's 32-bit file-offset limit. The i386 test
keeps the original driver, allocates windows with `ALLOCATE_TLB` and programs
their registers using the BAR0 mapping from `QUERY_MAPPINGS`. It maps BAR2
through the PCI sysfs `resource2` file, and uses `PIN_PAGES` and
`UNPIN_PAGES` for a single guest RAM page. Both paths verify the same
DMA, MSI, BRISC and Tensix results.
