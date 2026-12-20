# AEMU project direction

AEMU runs Linux programs and boots Linux on i386, x86-64, AArch64, LoongArch64 and RISC-V64. Use this page to connect a proposed change to the design and choose a test that demonstrates its effect.

## Design priorities

The [architecture guide](ARCHITECTURE.md) identifies the code that owns each operation. The [decision records](docs/decisions/README.md) explain how those boundaries affect observable behavior.

- Share logic across targets and execution modes when the behavior matches. Keep instruction semantics, ABI layouts and board wiring with their owners.
- Preserve the single-threaded functional model. Advance device work in bounded steps. Keep vendor SDKs and binaries outside the default emulator build.
- Preserve observable instruction boundaries. A debugger, plugin or reference caller needs the correct PC and retirement count on both success and fault paths.
- Use failures in real applications and drivers to identify missing behavior. Add a focused regression for the underlying operation.

## Priorities after v0.3.0

1. **Keep CPU capabilities observable.** For a new feature, compare
   `-cpu help` and the Monitor with guest discovery and an instruction
   that uses it. Include the disabled case. Use the same dependency
   rules for command-line configuration and checkpoint validation.
2. **Exercise recovery at device boundaries.** Pair a normal transfer
   with a reset, suspended device or changed mapping. Check which bytes
   and completions reached the guest. Reuse the existing DMA, queue,
   timer and interrupt paths when adding a transport.
3. **Extend compute from reproducible workloads.** Prefer a small input
   that exposes an instruction, layout or driver discrepancy. Reduce it
   to an SDK-free test where possible. Keep optional application checks
   for integration and confirm the expected device actually ran the work.
4. **Measure the work before tuning it.** Compare outputs first. Record
   the compiler, model input, quantization, launch count and execution
   boundary. Separate kernel-only measurements from guest boot and model
   loading. Keep an ordinary portable build in the comparison.

The single CPU thread and functional timing model remain the baseline.
Graphics, multi-GPU training and cycle-accurate performance prediction
are outside these priorities.

## What the evidence covers

Choose a test that exercises the path named in the change. A driver probe establishes discovery. A compute test must also check device work and the result.

| Change | Evidence to collect |
| --- | --- |
| CPU execution | Compare the same guest instructions and enabled features with a [reference emulator](README.md#differential-instruction-tests). Check replay and faults. |
| Linux process behavior | Exercise [ELF loading, syscall translation and signals](README.md#linux-user-mode-abi) on the affected ABIs. |
| Machine or device lifecycle | Check reset, IRQ delivery and instance isolation. For [checkpoints](README.md#checkpoints), check restore or the expected rejection. |
| Storage | Test the [block backend](block/README.md), the [PCI transport](hw/pci/README.md) and persistent data after [a distribution boot](tests/functional/distro/README.md). |
| Accelerators | Distinguish direct submissions from [driver and application tests](docs/changes-since-v0.2.0.md#interpret-accelerator-results). Check that the application actually used the intended device. |
| Interpreter performance | Hold the guest binary, compiler, flags and host CPU constant. Compare guest results and [instruction rates](AGENTS.md#builds-and-validation). |

The [CI workflow](.github/workflows/ci.yml) defines automated coverage. Run the [NVIDIA driver tests](tests/functional/b200/nvidia/README.md) separately for changes to that path.

## Where to record changes

Keep supported behavior and reproduction commands in the subsystem guide. Record a changed design constraint in [docs/decisions](docs/decisions/README.md). Add user-visible compatibility changes to the [migration guide](docs/changes-since-v0.2.0.md). Keep pending work and its acceptance criteria in the task or issue.
