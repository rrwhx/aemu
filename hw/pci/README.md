# PCI functions and DMA

The [root bus](pci.c) owns PCI functions, assigns BARs and routes memory
transactions. [Configuration space](config.c) defines register access and
capabilities. [Interrupt delivery](irq.c) handles INTx, MSI and MSI-X.
The [PCI device interface](../../include/hw/pci/pci.h) is common to all five
system targets.

## Configuration space

ECAM supports aligned 1, 2 and 4 byte accesses to each function's 4 KiB
configuration space. On a PC, CF8/CFC reaches the same first 256 bytes.
Unimplemented fields read as zero on an existing function. Reads of
absent functions return all ones.

Allocate an endpoint with `pci_device_new`. Finish each attempt with
`pci_device_finish`. Success publishes the function as a child of the
bridge. Failure releases its timers and resources and leaves the slot
available for another attempt.

At construction, call `pci_add_capability` for the conventional linked list
or `pci_add_ext_capability` for the extended list starting at 0x100. Both
allocate aligned entries and link them only when they fit. Endpoints
provide a read-only Device Serial Number derived from the virtual slot.
It survives resets. Changing command-line device order can change it.

Bytes default to read-only. Use `pci_config_writable` for read/write fields.
The PCI core handles the write-one-to-clear error bits in PCI Status,
including writes that also update PCI Command. Set the initial values,
register all BARs and capabilities, then call `pci_assign_bars` to save the
firmware configuration for a machine reset.

## Resizable BARs

Register each memory BAR with its reset size. Pass one mask per BAR to
`pci_add_rebar`. Bit *n* permits an aperture of 2^*n* MiB. Set the mask
to zero for a fixed BAR. Each nonzero mask must include the reset size.
An MSI-X table and its pending bit array must fit the smallest supported
size, regardless of registration order.

A guest resizing a BAR must first disable memory decoding in D0. A
supported size changes the address mask for both sizing probes and MMIO
accesses. The guest assigns an aligned base and re-enables decoding.
Unsupported writes leave the current size intact. Machine reset and
function level reset (FLR) restore the initial size.

[Board setup](../core/platform.c) budgets high MMIO space for large
framebuffers. The default high window is 32 GiB. It can grow in powers
of two or shrink when guest RAM approaches the physical address limit.
ACPI and the device tree describe the window that the bus actually uses.
A guest may lack space for a supported size, especially on i386.

## Power and reset

| Action | Effect on the selected function |
| --- | --- |
| Write 3 to the PMCSR state field | Enter D3hot. Configuration remains accessible. Stop BAR and ROM decoding, DMA, interrupt delivery, backend polling and device timers. |
| Write 0 to the PMCSR state field | Return to D0. Retain configuration and queue state, resume timers with their remaining delays and deliver eligible pending interrupts. |
| Set Device Control bit 15 in D0 | Perform FLR synchronously and clear the trigger. Cancel pending work, clear IRQs, message state, bus mastering, memory decoding and BAR addresses, then reset the endpoint. |
| Reset the machine | Reset all functions and restore their firmware-assigned resources. |

The PM capability advertises D0 and D3hot with `No_Soft_Reset`. D1 and D2
writes leave the state unchanged. D3cold and PME wake events are outside
this model. Pending MSI-X vectors still require bus mastering and an
unmasked vector and function before delivery. A shared INTx wire stays
asserted if another function is driving it.

Use `pci_timer_init` for deadlines in guest time. Use the function's
`parent_obj.work` for queued DMA. D3hot pauses both. Clearing bus
mastering pauses queued DMA. A device reset callback clears its own
queues and registers. A guest using FLR directly must reprogram the
function before using it again. Linux's sysfs reset path saves and
restores configuration around FLR.

## DMA address spaces

The [DMA API](../../include/hw/core/dma.h) uses guest physical addresses.
`DMA_READ` fetches guest data, `DMA_WRITE` stores data into guest memory and
`DMA_RW` covers read-modify-write operations. Platform devices and PCI
functions share the machine's RAM map. Each PCI function can access RAM
only while it is in D0 with bus mastering enabled.

* `dma_map` and `pci_dma_map` return a pointer only if the full span fits
  in one RAM region. Use it within the current callback.
* `dma_read` and `dma_write` can copy across adjacent RAM regions.
  A failure on a later piece leaves earlier copies in place.
* DMA excludes ROM, MMIO and unmapped holes. Interrupt messages go to the
  board's MSI controller separately.
* `pci_peer_bar` resolves a BAR on the same root bus.
  It checks the initiator's bus mastering and looks up the
  target's current memory decoding and power state. The GB100 model uses
  this lookup for explicitly configured peer framebuffer accesses.
  Ordinary DMA stays limited to guest RAM.

### PCIe AtomicOps

A function with `atomic_requester` set can enable requests through Device
Control 2. `pci_dma_atomic_map` checks that bit, bus mastering, power state,
natural alignment and the target RAM range. The root bus accepts FetchAdd
and Swap on 32-bit and 64-bit words and compare-and-swap on 32-bit,
64-bit and 128-bit words. The destination must be guest RAM.

After validating every target, call `dma_atomic_update` in the same
callback. It returns the old value through the operand array even when
the comparison fails. Guest execution and device callbacks run on one
host thread. The model has no peer AtomicOp completer.

## Validation

Run `make -C build check-pci` for host tests including
segmented DMA transfers, function isolation, power transitions, reset,
BAR resizing and AtomicOps. The [Linux MI300X test](../../tests/functional/mi300x-linux/README.md)
checks a real sysfs FLR followed by two GPU dispatches.
