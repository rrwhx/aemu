# Scripts

Helper programs and data used by the build, tests and maintenance commands.

| Path | Purpose |
| --- | --- |
| [`build-distro-kernel.sh`](build-distro-kernel.sh) | Build a direct-boot Linux kernel and matching module tree. |
| [`check-docs.py`](check-docs.py) | Check relative inline Markdown links and heading anchors against the Git checkout. |
| [`check-qemu-sources.py`](check-qemu-sources.py) | Verify QEMU-derived files against [`qemu-sources.json`](qemu-sources.json); `--qemu-src` also checks the pinned upstream objects. |
| [`format.py`](format.py) | Format tracked non-derived C sources (`.c`, `.h`, `.cc` and test `.c.inc` fragments) with the root `.clang-format`. Use `--check` to report differences. In a source archive, pass explicit file paths. |
| [`gen-interp-decoder.py`](gen-interp-decoder.py) | Split decodetree output and emit typed instruction replay wrappers. |
| [`gen-linux-syscalls.py`](gen-linux-syscalls.py) | Generate guest syscall tables or verify their names against a QEMU checkout. |
| [`ldscripts/aemu-core.map`](ldscripts/aemu-core.map) | Exported symbols for the shared execution-core libraries. |
| [`ldscripts/loongarch64.lds`](ldscripts/loongarch64.lds) | LoongArch linker script with its upstream notice. |
| [`qemu-sources.json`](qemu-sources.json) | Pinned QEMU revision and checksums for provenance checks. |
| [`decodetree.py`](decodetree.py) | Upstream QEMU decoder generator; pinned and verified, do not edit unnecessarily. |
