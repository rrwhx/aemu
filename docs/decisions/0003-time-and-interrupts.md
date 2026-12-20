# 3. Share guest time and separate interrupt delivery

**Context.** A halted CPU can wake for a deadline or external input. A
masked interrupt can remain pending after a timer expires. Monitor stops
must preserve guest time in both clock modes.

**Decision.** Use the machine clock and schedule CPU and device deadlines
through the shared event loop. The owner updates timer state and its IRQ
output. The controller arbitrates and the CPU applies its wake and exception
rules. Architectural comparators follow CPU lifetime. PIT and CLINT belong
to the board.

`GuestTimer` is embedded in its owner and registered with one
`MachineState`. Following QEMU's `QEMUTimer`/`QEMUTimerList` split, the
machine is only AEMU's single-threaded clock and notification context: it
keeps armed timers sorted by absolute machine-tick deadline, arms and
disarms only on explicit state changes, and removes a timer from the active
list before invoking its callback so the callback may rearm or delete it.
This makes the next running deadline O(1), removes any fixed timer count,
and keeps multiple machine/core instances independent. An optional idle
callback reports only deadlines that can wake a halted CPU. Deadlines are
re-evaluated when an owner's configuration changes, at reset, and after
checkpoint restore.

The machine's event loop notifies the interpreter when the earliest
deadline changes or work becomes runnable. A device's `GuestTimer` owns
its deadline. After expiry the queued work itself records that the device
still has work to do. Use `device_timer_schedule` to replace a deadline and
`device_timer_kick` to shorten it to the next tick. Pausing preserves the
remaining delay. Work already queued resumes on the next tick.
Count an interrupt only when the CPU accepts it.

On restore, distinguish a timer deadline from a sampled interrupt level.
The [PIT](../../hw/timer/i8254.c) saves the actual IRQ0 output. Computing
the mode 3 waveform at reset can otherwise create a spurious rising edge.
The [GICv2](../../hw/intc/arm-gicv2.c) saves both PPI and SPI input levels
separately from the software-pending bits. A later timer update can
reassert some PPIs, which can hide a missing controller field in a boot test.
The [UART](../../hw/char/serial.c) converts its full four-character FIFO
timeout using the board clock before rounding up to machine ticks.

Use `work_schedule` for work that is already runnable. The machine samples
timers before dispatching queued work. Repeated notifications coalesce.
A callback that queues itself runs again in the next round. The event loop
polls device and console descriptors together and skips the blocking wait
while work is ready. Each queue slice resolves its DMA mappings again.

The command-line instruction clock counts nanoseconds from the last
restore point. Keep the saved virtual time and retirement count as an
anchor. Translate absolute hardware deadlines back to instructions with
upward rounding, so fractional ticks cannot cause an early interrupt.
Sleep policy belongs to the machine idle loop. An embedding caller retains
control of scheduling when a flat core halts.

In Linux-user mode a CPU profile can require an instruction-based cycle
counter. Only an explicit `-icount` changes the command-line process clock.
RISC-V `rdtime` follows the Linux monotonic clock. Host `timerfd` descriptors
keep their own time, so absolute deadlines with `-icount` return
`EOPNOTSUPP`.

**Consequences.** A host-only timer source cannot account for
instruction-driven time. Check active execution, idle wake, simultaneous input,
masking and restore when changing deadline handling.

[Clock](../../hw/core/clock.c) · [Timers](../../hw/core/timer.c) · [CPU events](../../accel/interp/exec-events.c) · [Event loop](../../hw/core/event-loop.c) · [Wake tests](../../tests/functional/frontend/check_devices.py)
