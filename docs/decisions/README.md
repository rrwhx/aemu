# Architecture decisions

These records describe the current implementation. Each names a constraint,
the decision and an observable consequence. For a change that reverses a
decision, record the new rationale and link the superseded record. Routine
fixes and test results belong with their implementation.

1. [Cache a single instruction](0001-instruction-replay.md)
2. [Invalidate translations and restore cold](0002-translation-state.md)
3. [Share guest time and separate interrupt delivery](0003-time-and-interrupts.md)
4. [Run functional accelerators on the CPU thread](0004-functional-accelerators.md)
5. [Configure each device in one argument](0005-device-options.md)
6. [Share kernel execution and preserve fault boundaries](0006-launch-and-replay.md)

[Architecture](../../ARCHITECTURE.md) · [Project direction](../../ROADMAP.md)
