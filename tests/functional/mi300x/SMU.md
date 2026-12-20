# MI300X system management unit

The [PCI test](smu.h) exercises MP1 through guest MMIO. Run it with the
other accelerator checks from the repository root. The runner boots the
same test with the default and deterministic guest clocks on every board.

```sh
python3 tests/functional/accelerator/check.py --build-dir build
```

The test reads the firmware-ready flag through NBIO, clears the mailbox
response, writes the argument and issues a command. It checks feature
enablement, clock limits, the sample counter and data written into both
VRAM and guest RAM. The test also disables PCI bus mastering, submits
invalid buffers, checks the FRU checksum, exercises EEPROM page wrap and
verifies that a malformed command cannot partially program the EEPROM.

## Modeled interface

[MP1](../../../hw/accel/mi300x/smu.c.inc) implements a synchronous subset
of the 13.0.6 mailbox. The virtual interface reports 85.47.0. AEMU serves
these requests directly in C without executing SMU firmware. The mailbox
returns `0xfe` for unknown commands, `0xfd` for missing prerequisites and
`0xff` for invalid requests.

- The driver table uses MMHUB VMID 0. A single page-aligned buffer holds
  either the 2,268-byte version 0 metrics layout or an I²C request with
  at most 24 commands.
- The enabled mask covers data collection and GFXCLK. A metrics request
  samples the compute queues. A pending compute dispatch selects the
  upper graphics clock limit, and an idle device selects the lower one.
  The limits default to 500 and 2,100 MHz. SOC, UCLK and FCLK use 1,200,
  1,300 and 1,800 MHz respectively. VCLK, DCLK and LCLK use 1,000 MHz.
  These values are telemetry. The interpreter has no thermal or voltage
  model and does not pace execution by the reported frequencies.
- I²C port 0 exposes a 256 KiB RAS EEPROM at 7-bit addresses 0x54–0x57.
  Its contents survive controller resets during one emulator run. Address
  0x58 holds read-only IPMI product information. Each PCI slot has its
  own serial number and GPU identifier.
- Hardware fault injection, page retirement, trusted applications and
  firmware-driven GPU recovery are outside this interface.

The protocol follows the Linux amdgpu source under
`drivers/gpu/drm/amd/pm/swsmu`, particularly `smu13/smu_v13_0_6_ppt.c`
and the `smu_v13_0_6_ppsmc.h`, `smu_v13_0_6_pmfw.h` and
`smu13_driver_if_v13_0_6.h` headers in `inc/pmfw_if`. The EEPROM
transactions follow `amdgpu/amdgpu_eeprom.c` in the same AMD driver tree.
