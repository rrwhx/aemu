#!/usr/bin/env python3
"""Cross-check guest NVML and UVM results against hardware events."""

from pathlib import Path
import re
import sys


def check(condition, reason):
    if not condition:
        raise SystemExit(reason)


def fields(line):
    return dict(word.split("=", 1) for word in line.split() if "=" in word)


def management(log, trace):
    version = re.search(r"^gb100 (?:GSP |guest vgx=\S+ )driver=(\S+)", trace, re.M)
    row = re.search(r"^NVIDIA B200, 00000000:00:01.0, ([\d.]+), (\d+), (\d+), P0$", log, re.M)
    check(row and version and row[1] == version[1], "NVML properties differ from guest driver")
    check(0 < int(row[3]) <= int(row[2]), "Invalid NVML memory accounting")
    check(log.count("/nvidia-smi exit=0") == 4, "Incomplete NVML query sequence")
    # The same BDF must identify the same GPU in /proc, -L and -q.
    uuid = "GPU-41454d55-2047-4231-3030-000008000000"
    found = re.findall(r"UUID\s*:\s*(GPU-[0-9a-f-]+)", log)
    check(found == [uuid] * 3, f"Inconsistent GPU UUIDs: {found}")
    fb = re.search(r"FB Memory Usage\s+Total\s+: (\d+) MiB", log)
    bar = re.search(r"BAR1 Memory Usage\s+Total\s+: (\d+) MiB", log)
    resize = re.search(r"AEMU_REBAR_OK base=\S+ size=(\d+) MiB", log)
    check(fb and fb[1] == row[2], "Framebuffer size differs between NVML queries")
    check(bar and int(bar[1]) == (int(resize[1]) if resize else 256), "Unexpected BAR1 aperture")
    ops = re.search(r"Atomic Caps Outbound\s+: ([^\n]+)", log)
    expected = "FETCHADD_32 FETCHADD_64 SWAP_32 SWAP_64 CAS_32 CAS_64 CAS_128"
    check(ops and ops[1].split() == expected.split(), "Missing PCIe requester atomics in NVML")
    if "gb100 GSP driver=" in trace:
        check(trace.count("gb100 sysmem ") >= 3 and "gb100 control=0x90cd0101" in trace
              and "goeimport: step" not in log, "Missing GSP operational event buffers")


def fault_event(log, trace, expected):
    faults = [fields(line) for line in trace.splitlines() if line.startswith("gb100 fault channel=")]
    check(len(faults) == 1 and faults[0]["xid"] == expected, f"Expected one Xid {expected}")
    if "gb100 GSP driver=" in trace:
        check("gb100 event dropped" not in trace and "GpuOpEventImport:" not in log,
              "Dropped or malformed GSP operational event")
        published = re.findall(r"^gb100 event published client=(\S+) xid=(\d+) put=(\d+) bytes=(\d+)",
                               trace, re.M)
        check(len(published) == 1 and published[0][1] == expected, "Missing GSP fault record")
        client, _, put, length = published[0]
        check(f"gb100 event drained client={client} get={put} bytes={length}\n" in trace and
              "gb100 reply fn=0x1003 seq=0 result=0" in trace and "gb100 interrupt vector=0 " in trace,
              "The driver did not consume the fault record")
    return faults[0]


def clients(trace, event):
    # Different clients may allocate the exact same channel handle.
    grids = [fields(line) for line in trace.splitlines() if line.startswith("gb100 grid ")]
    failures = [i for i, g in enumerate(grids) if g["error"] != "0"]
    check(len(failures) == 1 and grids[failures[0]]["error"] == "7", "Expected one child trap")
    fault = failures[0]
    child = grids[fault]["client"]
    parent = grids[-1]["client"]
    check(parent != child and {g["client"] for g in grids} == {parent, child},
          "Expected two live CUDA clients and a surviving parent")
    contexts = {g["channel"] for g in grids[:fault] if g["client"] == parent}
    check(len(contexts) >= 2 and grids[-1]["channel"] in contexts,
          "Expected two parent contexts and reuse of the primary after the trap")
    check(any(g["client"] == child for g in grids[:fault]) and
          all(g["client"] == parent for g in grids[fault + 1:]), "Unexpected child execution")
    check(event["client"] == child and event["channel"] == grids[fault]["channel"],
          "Trap routed to the wrong channel")


def host_atomics(serial, trace):
    check("atomic caps type=0 requester=1 supported=1" in trace, "Inactive host AtomicOps")
    if "host native atomics partial=" in serial:
        check("host native atomics partial=1 add=0x1f swap=0x1b cas=0x3b fadd=0" in serial,
              "Unexpected CUDA host AtomicOps capabilities")
    operations = set(re.findall(r"^gb100 PCIe atomic op=(\d+) bytes=(\d+) ", trace, re.M))
    for op in ("1", "2", "3"):
        for width in (("4", "8", "16") if op == "3" else ("4", "8")):
            check((op, width) in operations, f"Missing PCIe atomic op={op} bytes={width}")


def residency(log, size, mode):
    records = [fields(line) for line in log.splitlines() if line.startswith("UVM residency ")]
    if not records:  # CUDA 12.8 does not provide cudaMemGetLocationInfo.
        check("UVM location query" not in log, "Missing location samples")
        return
    pressure = mode == "pressure"
    stages = ["initial"] + ["updated"] * (2 if pressure else 8) + ["returned"]
    check([r["stage"] for r in records] == stages, "Incomplete UVM residency checks")
    stride = int(records[0]["stride"])
    samples = (size + stride - 1) // stride
    for r in records:
        check(int(r["stride"]) == stride and int(r["samples"]) == samples and
              int(r["gpu"]) + int(r["host"]) == samples, "Incomplete UVM residency sample")
    gpu = [int(r["gpu"]) for r in records]
    check(gpu[0] == gpu[-1] == 0, "Expected CPU residency before and after the test")
    if pressure:
        check(all(0 < count < samples for count in gpu[1:-1]), "Expected split CPU/GPU residency")
    elif stride == 65536:
        check(gpu[1] > 0 and gpu[-2] == samples and gpu[1:-1] == sorted(gpu[1:-1]),
              "Expected access-counter migration to the GPU on a 64 KiB kernel")
    elif stride == 4096:
        # R580 through R620 service notifications without migrating on 4 KiB kernels.
        check(not any(gpu), "Unexpected migration on a 4 KiB kernel")


def managed(log, trace, mode):
    alloc = re.search(r"UVM allocation=(\d+) total=(\d+) free=(\d+) base=(0x[0-9a-f]+)", log)
    check(alloc, "Missing managed allocation")
    size, total, _, start = (int(x, 0) for x in alloc.groups())
    residency(log, size, mode)
    faults = re.findall(r"^gb100 page fault .* addr=(0x[0-9a-f]+)", trace, re.M)
    replays = re.findall(r"^gb100 replay .* addr=(0x[0-9a-f]+)", trace, re.M)
    if mode == "pressure":
        check(size > total, "Allocation did not exceed available device memory")
        check(faults and faults == replays and all(start <= int(x, 0) < start + size for x in faults),
              "Expected fault and replay inside the oversubscribed allocation")
        return
    check(not faults and not replays, "A fault could explain the observed migration")
    records = [fields(line) for line in trace.splitlines() if line.startswith("gb100 access counter=")]
    check(records and "gb100 interrupt vector=65 " in trace, "Missing C365 access notification")
    last = {}
    for r in records:
        addr, base, mask = (int(r[k], 0) for k in ("addr", "base", "mask"))
        check(start <= addr < start + size and not addr % 65536 and base == addr & -(2 << 20)
              and mask & (1 << ((addr - base) >> 16)) and int(r["count"]) == 2,
              "Unexpected access counter address, mask or threshold")
        last[r["counter"]] = r["put"]
    for i, put in last.items():
        check(f"gb100 access drained buffer={i} get={put}\n" in trace,
              f"Guest did not drain buffer {i}")


if __name__ == "__main__":
    output = Path(sys.argv[1])
    sample = sys.argv[2]
    serial = (output / "serial.log").read_text(errors="replace")
    events = (output / "gb100.log").read_text()
    if sample == "nvidia-smi":
        management(serial, events)
    elif sample == "hostAtomics":
        host_atomics(serial, events)
    elif sample in ("clients", "vmGraph", "operations"):
        event = fault_event(serial, events, "31" if sample == "vmGraph" else "13")
        if sample == "clients":
            clients(events, event)
    elif sample == "managed":
        managed(serial, events, sys.argv[3])
    else:
        raise SystemExit("Unexpected sample")
