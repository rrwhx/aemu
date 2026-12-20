# Third-party sources and notices

Start with the [repository licensing notice](../LICENSE). This inventory
identifies source groups and their accompanying notices. Check the header
of the file you plan to use, including any notices for portions of a file.
For functional specifications and independent implementations used to
check the models, see [reference sources](reference-sources.md).

## CPU, runtime and board code

| Material | Source and notices |
| --- | --- |
| QEMU decoder inputs, generator, helpers and headers | [QEMU-derived files](qemu-derived-files.md) lists the pinned and additional adapted files. The [source manifest](../scripts/qemu-sources.json) records paths, the upstream revision and SHA-256 values for 39 files, including local checksums for three adapted files. The manifest covers a subset of the tree. |
| QEMU-derived SoftFloat | [SoftFloat implementation](../fpu/softfloat.c) and [headers](../include/fpu/softfloat.h) retain SoftFloat 2a, BSD and GPL notices for the respective portions. |
| ARM estimates and x86 math | See the original notices and adaptation notes in [estimate.c](../target/arm/interp/estimate.c) and [x87-math.c](../target/i386/interp/x87-math.c). |
| Serial and RISC-V interrupts | [Serial](../hw/char/serial.c) and [PLIC](../hw/intc/riscv-plic.c) retain copyright and permission notices. |
| Common utilities | [Queue macros](../include/qemu/queue.h) retain the Regents of the University of California notice. [xxHash](../include/qemu/xxhash.h) carries its BSD 2-Clause text. See also the notices in [host utilities](../include/qemu/host-utils.h) and [128-bit arithmetic](../util/int128.c). |
| Linux userspace API | [RISC-V hwprobe](../linux-user/riscv/hwprobe.h) and [VirtIO RTC](../include/linux/virtio_rtc.h) retain their SPDX expressions. See the [Linux syscall exception](../LICENSES/Linux-syscall-note) and the RTC header's [BSD option](../LICENSES/BSD-3-Clause). |
| LoongArch linker script | [The linker script](../scripts/ldscripts/loongarch64.lds) retains the Free Software Foundation copying notice. |

The tree includes the [GPL version 2](../LICENSES/GPL-2.0.txt) and
[LGPL version 2.1](../target/arm/COPYING.LIB) texts. The version and any
later-version option depend on each source notice.

To verify both local files and the pinned Git objects, run
`python3 scripts/check-qemu-sources.py --qemu-src /path/to/qemu`.

## Accelerator code and data

| Component | Provenance and license files |
| --- | --- |
| AMD gfx942 opcode tables | [Generator](../hw/accel/mi300x/gen-opcodes.py), [tables](../hw/accel/mi300x/opcodes.h) and [AMD notice](../hw/accel/mi300x/LICENSE.opcodes) |
| Tenstorrent Wormhole | [ttsim revision and C port](../hw/accel/wormhole/ttsim/README.aemu.md), [Apache 2.0](../hw/accel/wormhole/ttsim/LICENSE), [NOTICE](../hw/accel/wormhole/ttsim/NOTICE) and [upstream clarification](../hw/accel/wormhole/ttsim/LICENSE_understanding.txt) |
| NVIDIA class definitions and resource manager | [Class notices](../hw/accel/b200/LICENSE.classes), [RM notice](../hw/accel/b200/LICENSE.rm) and [driver interface](../hw/accel/b200/README.md#nvidia-driver-interface) |
| Blackwell instruction data | [Decoder generator](../hw/accel/b200/gen-sass.py), [reference revision](../hw/accel/b200/README.md) and [MIT license](../hw/accel/b200/LICENSE.sass) |
| Test programs and streams | [Blackwell PTX inputs](../tests/functional/b200/kernels.ptx) and [assembly script](../tests/functional/b200/assemble.py), [gfx942 sequences](../tests/functional/accelerator/mi300x-kernels.h), [Vela command streams](../tests/functional/accelerator/ethos-u65-kernels.h) |

## Separately supplied inputs

The build uses host libraries described in the [build instructions](../README.md#build).
Distribution images, guest kernels, CoreMark, vendor SDKs, driver modules,
firmware bundles and model weights are separate test inputs. The release
source tree excludes the local test workspace.
