# AEMU contributor notes

## Start here

- AEMU shares a single-threaded functional interpreter across five targets
  and two modes. Use the [source map](README.md#source-layout) and
  [architecture guide](ARCHITECTURE.md) to find the owner of a change.
  Read its guide and an existing test. See [project priorities](ROADMAP.md).
- Keep shared behavior in one place. Isolate ISA, ABI and board differences.
  Prefer the smallest correct implementation that covers real callers.
  Before adding an interface, identify the emulator or tool that needs it.
  If a test needs unrelated devices, globals or many stubs, revisit ownership.
  See the [lifecycle tests](tests/functional/pci/lifecycle.c).
- Keep build inputs in one place. Tests can reuse source groups while
  independently checking products, flags and observable behavior.
- Keep scratch files, downloads and logs under `.ai-workspace/` in this checkout.
  Only this file and the root `.gitignore` may name that directory. Set the
  paths in the shell before running experiments from the repository root.

  ```sh
  export WORK_DIR="$PWD/.ai-workspace/work"
  export TMPDIR="$PWD/.ai-workspace/tmp"
  export AEMU_TCG_WORK="$WORK_DIR/tcg"
  mkdir -p "$WORK_DIR" "$TMPDIR"
  ```

  Use `--output "$WORK_DIR/boot-matrix"` for local boot logs.
  Keep reusable inputs separate. Protect private recordings.
  Use `snapshot=on` for disk smoke tests and disposable copies for persistence.
- Assume a fresh clone has no local images or SDKs. Cite tracked tests,
  commands or versioned upstream sources in guides. Keep private logs and
  machine-specific paths out of published documentation.
- Record design constraints in [decisions](docs/decisions/README.md) and
  compatibility changes in [migration notes](docs/changes-since-v0.2.0.md).
  For unfinished work, report versions, command, last success, first failure
  and next check in the issue or change description.

## Builds and validation

- Run `./configure --build-dir=DIR` once per profile, then
  `make -C DIR -j8 TARGET...`. All targets share one configuration.
  See [test coverage](README.md#reproduce-the-linux-and-coremark-checks)
  and [guest toolchain overrides](tests/guest_toolchain.py).
- Keep `obj/common` independent of guest macros. For objects shared across
  modes, preserve PIC and [macro checks](include/exec/poison-shared.h).
  Inspect object paths and flags with `make -n` when moving sources.
- Include `qemu/osdep.h` first in new AEMU host C files. Guest programs use
  guest headers. Format owned files with `python3 scripts/format.py`.
  Preserve upstream style and check [QEMU provenance](scripts/qemu-sources.json)
  and [local adaptations](docs/qemu-derived-files.md) before editing imports.
  Document necessary deviations. Leave third-party code unformatted.
  Run `make -C DIR check-maintenance` in a Git checkout to check for private
  paths and verify source checksums, local documentation links and formatting.
- Check results, side effects and failures. Use a focused regression for the
  operation and a guest test for board wiring or driver behavior.
- For performance comparisons, match guest binary, input, host CPU, compiler,
  flags and clock settings. Verify output first. Use `STAT=1` on both builds
  for `aemu-stat:` rates. Separate microbenchmarks from application timings.
  Include the memory cost and regressions when reporting an optimization.

## Checks by subsystem

- **Interpreter, CLI and build** — Run `check-frontend`. For MMU changes also
  check GCC 11 with `DEBUG=1`. Preserve fault PC and retirement boundaries.
  Use [interpreter control](include/exec/interp-control.h) for tooling.
  Keep debug virtual reads separate from physical RAM copies. Preserve the
  last executed PC for `difftest_pccpy` and the resume PC on syscall stops.
  Exercise difftest and cosim for reference initialization or timer changes.
- **Devices** — Compare the specification, QEMU and Linux using the
  [references](docs/reference-sources.md). Distinguish protocol violations
  from compatibility differences. Update references when changing a model.
  Run `check-devices`. For console changes, test Ctrl+A with a full UART
  during execution and idle wait. Serial Ctrl+C goes to the guest.
- **Linux boot** — Record kernel, initrd, effective command line and bypasses.
  For [published images](tests/functional/linux-boot/README.md#test-the-published-kernels),
  record the build ID and archive digest. Check the BusyBox result and
  CoreMark CRCs. The independent smoke initrd requires `AEMU_INIT_OK`.
  Require poweroff and exit zero. Keep tinyconfig and stock kernel results
  separate. On x86 exercise ELF and bzImage.
- **Accelerators** — Share engines across [host CUDA](cuda/README.md) and
  [guest devices](hw/accel/README.md). Preserve the
  [first channel fault](docs/decisions/0006-launch-and-replay.md).
  Exercise immediate completion and multi-slice grids. Change SM100 acceptance
  in [gen-sass.py](hw/accel/b200/gen-sass.py) and
  [regenerate both tables](hw/accel/b200/README.md#sources-and-regeneration).
  Test decoding and execution with `check-engines check-cuda check-devices`.
  Use `check-cuda-sdk` for optional toolkit comparisons. For guest Tensor Core
  checks, enable statistics and record driver, toolkit and kernel versions.
