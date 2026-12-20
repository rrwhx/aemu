# Wormhole source provenance

Imported from [Tenstorrent ttsim at 26ee6f8](https://github.com/tenstorrent/ttsim/tree/26ee6f8400ef3437dd572c86d5e66449eb75aa44)
under the [Apache License 2.0](LICENSE). The upstream [NOTICE](NOTICE) and
[license clarification](LICENSE_understanding.txt) accompany the source.

This directory contains the single-chip Wormhole B0 execution paths
ported to GNU C11. Only the three Wormhole JSON files and the source
are inputs. Four Python generators write the decoders and register
definitions into the selected build directory.

## Local changes

* `sim.c` and `sim.h` bind chip state, DRAM mappings and clock to a device.
* `clock.c` uses the active-tile loop from `libttsim.cpp`. Each active tile
  advances once per step to bound the work done by a guest timer.
* `tile.c` gives Tensix and Ethernet tiles a common NoC implementation.
  An ARC command queue follows the Wormhole host protocol in
  [tt-kmd](https://github.com/tenstorrent/tt-kmd/tree/fb2352eafac9a9dd92727397223c4e236077f55c).
  Multi-chip initialization and Ethernet firmware are omitted.
* `pcie.c` bounds synchronous DMA transfers and checks for address wrap.
* `rv32.c` specializes `riscv_impl.h` to the tile cores. The decoder
  dispatches RV32IM instructions to C functions and routes Tensix
  instructions to the appropriate pipe.
* `tensix.c` and `simd.h` retain vectorized matrix operations, using
  explicit unsigned lane masks, typed C helpers and the GCC/Clang vector
  extensions. Only nonzero reset values need to touch each tile's pages.
* The decoder and register generators emit C definitions. The AEMU bit
  field and endian accessors replace the corresponding C++ templates.

The [C binding](../chip.c) supplies the DMA callbacks and translates a
rejected operation into a device fault at the transaction boundary.
Each chip owns its state and error context. AEMU has no dependency on
an external simulator or firmware image.
