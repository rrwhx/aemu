import os
import shlex
import signal
import struct
import subprocess

from check_checkpoint import check_checkpoint_state
from frontend_common import ICOUNT_OPTIONS, HERE, ROOT, run


def check_riscv_pmp_reset(tmp):
    cc = shlex.split(os.environ.get("HOST_CC", "cc"))
    test = tmp / "riscv-pmp-reset"
    subprocess.run([*cc, "-std=gnu11", "-Wall", "-Werror", "-I.", "-Iinclude",
                    "-Itarget/riscv", "-DTARGET_RISCV64",
                    "-ffunction-sections", "-Wl,--gc-sections", HERE / "riscv-pmp-reset.c",
                    "target/riscv/pmp.c",
                    "-o", test], cwd=ROOT, check=True)
    run([test], 0)


def check_riscv(user, kernel, cc, prefix, tmp):
    scalar_probe = tmp / "rv64gc-user"
    subprocess.run([*cc, "-march=rv64gc", "-mabi=lp64d", "-nostdlib", "-static", "-no-pie",
                    "-o", scalar_probe, HERE / "riscv-rv64gc.S"], check=True)
    run([user, "-cpu", "rv64gc", scalar_probe], 0)
    run([user, "-cpu", "sifive-u54", scalar_probe], 0)
    run([user, "-cpu", "sifive-u54", scalar_probe, "b"], -signal.SIGILL)
    run([user, "-cpu", "rva22u64", scalar_probe, "b"], 0)
    run([user, "-cpu", "rva22u64,+zbc", scalar_probe, "v"], -signal.SIGILL)
    elf = tmp / "riscv-scalar-model"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-DDUMP_SCALAR_MODEL",
                    "-Wl,-Ttext=0x80001000,--build-id=none", "-o", elf,
                    HERE / "riscv-interrupts.S"], check=True)
    base = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", elf]
    for model, regions, sv57, b_ext, vector, zba in (
        ("sifive-u54", 8, False, False, False, False),
        ("rv64gc,+zbc", 16, True, False, False, False),
        ("rva22u64", 16, True, True, False, True),
        ("rva23u64,+zbc,-zawrs", 16, True, True, True, True),
        ("rva23u64", 16, True, True, True, True),
        ("max", 16, True, True, True, True),
    ):
        boot = [*base, "-cpu", model]
        blob = run(boot, 0).stdout
        if model == "rva23u64" and run(base, 0).stdout != blob:
            raise SystemExit("the RISC-V default CPU or device tree differs from rva23u64")
        expected = bytes([b_ext, vector, 8, 9 if sv57 else 8, 10 if sv57 else 8,
                          10 if sv57 else 8, 1, regions > 8, regions > 8])
        if blob[:len(expected)] != expected:
            raise SystemExit(f"{model}: unexpected MISA, SATP or PMP results {blob[:len(expected)]!r}")
        dtb = tmp / "riscv-model.dtb"
        dtb.write_bytes(blob[len(expected):])
        fdtget = ["fdtget", dtb, "/cpus/cpu@0"]
        isa = set(subprocess.check_output([*fdtget, "riscv,isa-extensions"]).split())
        legacy = subprocess.check_output([*fdtget, "riscv,isa"]).strip().split(b"_")
        letters = {bytes([letter]) for letter in legacy[0][4:]}
        mmu = b"riscv,sv57" if sv57 else b"riscv,sv39"
        if (isa != letters | set(legacy[1:]) or not legacy[0].startswith(b"rv64i")
                or subprocess.check_output([*fdtget, "riscv,isa-base"]).strip() != b"rv64i"
                or subprocess.check_output([*fdtget, "mmu-type"]).strip() != mmu
                or int(subprocess.check_output([*fdtget, "riscv,pmpregions"])) != regions
                or (b"v" in isa) != vector or (b"b" in isa) != b_ext
                or (b"zba" in isa) != zba or (b"zve64d" in isa) != vector
                or (b"zicbom" in isa) != (vector or model == "rva22u64")
                or (b"zbc" in isa) != ("+zbc" in model or model == "max")
                or (b"zawrs" in isa) != (vector and "-zawrs" not in model)):
            raise SystemExit(f"{model}: CPU and device tree disagree: {isa}")
        for extension in ("cbom", "cbop", "cboz"):
            prop = "riscv," + extension + "-block-size"
            if ("zi" + extension).encode() in isa:
                if int(subprocess.check_output([*fdtget, prop])) != 64:
                    raise SystemExit(f"{model}: incorrect {prop}")
            elif subprocess.run([*fdtget, prop], capture_output=True).returncode == 0:
                raise SystemExit(f"{model}: unexpected {prop}")
        if model in ("sifive-u54", "rva22u64"):
            check_checkpoint_state(kernel, boot, elf, prefix, tmp / f"{model}-state", blob)
    for test in ("b", "v"):
        run([user, "-cpu", "rv64gc", scalar_probe, test], -signal.SIGILL)
        run([user, scalar_probe, test], 0)
    run([user, "-cpu", "rv64gc,+zbc", scalar_probe, "c"], 0)
    run([user, "-cpu", "rv64gc,+zbc", scalar_probe, "v"], -signal.SIGILL)
    cfi = tmp / "riscv-cfi"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-o", cfi,
                    HERE / "riscv-cfi.S"], check=True)
    run([user, "-cpu", "max", cfi], 0)
    for probe_name in ("riscv-hypervisor", "riscv-shadow-pages", "riscv-pointer-masking"):
        elf = tmp / probe_name
        subprocess.run([*cc, "-nostdlib", "-static", "-no-pie",
                        "-Wl,-Ttext=0x80001000,--build-id=none", "-o", elf,
                        HERE / f"{probe_name}.S"], check=True)
        boot = [kernel, "-cpu", "max", *ICOUNT_OPTIONS, "-m", "64M", "-kernel", elf]
        if probe_name == "riscv-hypervisor":
            check_checkpoint_state(kernel, boot, elf, prefix, tmp / "riscv-vs-checkpoint", b"K")
        elif run(boot, 0).stdout != b"K":
            raise SystemExit(f"{probe_name}: unexpected privileged guest result")
    elf = tmp / "riscv-alternate-registers"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-mabi=lp64",
                    "-Wl,-Ttext=0x80001000,--build-id=none", "-o", elf,
                    HERE / "riscv-alternate-registers.S"], check=True)
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", elf, "-cpu"]
    model = "max,+zcmp,+zcmt,+zdinx,+zhinx"
    check_checkpoint_state(kernel, [*boot, model], elf, prefix, tmp / "riscv-zc-inx-checkpoint", b"K")
    for feature in ("zcmt", "zcmp", "zdinx", "zhinx"):
        if run([*boot, f"{model},-{feature}"], 0).stdout != b"F":
            raise SystemExit(f"RISC-V system -{feature} still accepted the disabled instruction")
    elf = tmp / "riscv-vector-length"
    boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", elf, "-cpu"]
    for vlen in (128, 256, 512, 1024):
        subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", f"-DVLEN={vlen}",
                        "-Wl,-Ttext=0x80001000,--build-id=none", "-o", elf,
                        HERE / "riscv-vector-length.S"], check=True)
        model = f"max,vlen={vlen},rvv_vl_half_avl=on,+zvabd"
        if vlen == 1024:
            check_checkpoint_state(kernel, [*boot, model], elf, prefix, tmp / "riscv-vector-checkpoint", b"K")
        elif run([*boot, model], 0).stdout != b"K":
            raise SystemExit(f"RISC-V system VLEN={vlen} failed")
    for feature in ("zama16b", "zkr", "zvabd", "zvfbfa"):
        if run([*boot, f"{model},-{feature}"], 0).stdout != b"F":
            raise SystemExit(f"RISC-V system -{feature} still accepted the disabled operation")
    run([kernel, "-cpu", "max,vlen=384", "-kernel", elf], 2, b"vlen must be")
    probe = tmp / "riscv-sstc"
    for model, flags in (("max", []), ("rva23u64", ["-DDISABLED"])):
        subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", *flags,
                        "-Wl,-Ttext=0x80001000,--build-id=none", "-o", probe,
                        HERE / "riscv-sstc.S"], check=True)
        boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", probe, "-cpu", model]
        if model == "max":
            check_checkpoint_state(kernel, boot, probe, prefix, tmp / "riscv-sstc-state", b"K")
        elif run(boot, 0).stdout != b"K":
            raise SystemExit(f"{model}: optional atomics, FP or Sstc failed")
    irq_probe = tmp / "riscv-interrupts"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie",
                    "-Wl,-Ttext=0x80001000,--build-id=none",
                    "-o", irq_probe, HERE / "riscv-interrupts.S"], check=True)
    result = run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", irq_probe], 0)
    if result.stdout != b"K":
        raise SystemExit(f"RISC-V CPU features, PLIC or CLINT regression: {result.stdout!r}")
    clock_probe = tmp / "riscv-clock-isa"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-DDUMP_CLOCK_ISA",
                    "-Wl,-Ttext=0x80001000,--build-id=none", "-o", clock_probe,
                    HERE / "riscv-interrupts.S"], check=True)
    for shift in (None, 0, 3, 10):
        timing = [] if shift is None else ["-icount", f"shift={shift},sleep=off"]
        blob = run([kernel, *timing, "-m", "64M", "-kernel", clock_probe, "-cpu", "max"], 0).stdout
        clock_dtb = tmp / "riscv-clock.dtb"
        clock_dtb.write_bytes(blob[16:])
        isa = subprocess.check_output(["fdtget", clock_dtb, "/cpus/cpu@0", "riscv,isa-extensions"]).split()
        if any((feature in isa) != bool(timing) for feature in (b"zkt", b"zvkt")):
            raise SystemExit("RISC-V timing capabilities disagree with the selected clock")
        if timing and struct.unpack("<QQ", blob[:16]) != (3 << shift,) * 2:
            raise SystemExit("RISC-V instruction clock changed with scalar/vector operand data")
    aia_dtb = tmp / "riscv-aia.dtb"
    aia_blob = run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", clock_probe,
                    "-cpu", "max", "-device", "virtio-rng-pci"], 0).stdout
    aia_dtb.write_bytes(aia_blob[16:])
    aplic_node = "/soc/interrupt-controller@c000000"
    compatible = subprocess.check_output(["fdtget", "-t", "s", aia_dtb, aplic_node, "compatible"]).strip()
    old_delegation = subprocess.check_output(["fdtget", "-t", "u", aia_dtb, aplic_node,
                                              "riscv,delegate"]).split()
    new_delegation = subprocess.check_output(["fdtget", "-t", "u", aia_dtb, aplic_node,
                                              "riscv,delegation"]).split()
    if (compatible != b"riscv,aplic" or len(new_delegation) != 3 or
            old_delegation != new_delegation or new_delegation[0] == b"0"):
        raise SystemExit(f"RISC-V APLIC delegation properties differ: "
                         f"{old_delegation!r} vs {new_delegation!r}")
    rv64gc_probe = tmp / "rv64gc-system"
    subprocess.run([*cc, "-march=rv64gc", "-mabi=lp64d", "-nostdlib", "-static", "-no-pie",
                    "-DTEST_RV64GC", "-Wl,-Ttext=0x80001000,--build-id=none",
                    "-o", rv64gc_probe, HERE / "riscv-interrupts.S"], check=True)
    gc_boot = [kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", rv64gc_probe, "-cpu", "rv64gc"]
    if run(gc_boot, 0).stdout != b"K":
        raise SystemExit("rv64gc disagrees with its ISA string or executed an optional instruction")
    prefix = tmp / "rv64gc-state"
    run(gc_boot, 0, b"checkpoint saved", data=f"\x01cckpt {prefix}\nquit\n".encode())
    directory, = tmp.glob("rv64gc-state_icount_*")
    if run([kernel, "-restore", directory], 0).stdout != b"K":
        raise SystemExit("rv64gc checkpoint lost instruction restrictions")
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie", "-DTEST_RVA23",
                    "-Wl,-Ttext=0x80001000,--build-id=none",
                    "-o", irq_probe, HERE / "riscv-interrupts.S"], check=True)
    prefix = tmp / "riscv-zbc-state"
    run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", irq_probe, "-cpu", "rva23u64,+zbc"], 0,
        b"checkpoint saved", data=f"\x01cckpt {prefix}\nquit\n".encode())
    directory, = tmp.glob("riscv-zbc-state_icount_*")
    restored = run([kernel, "-restore", directory], 0)
    if restored.stdout != b"K":
        raise SystemExit(f"RISC-V RVA23 preset, device tree or checkpoint regression: {restored.stdout!r}")
    clint_probe = tmp / "riscv-clint-checkpoint"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie",
                    "-Wl,-Ttext=0x80001000,--build-id=none", "-o", clint_probe,
                    HERE / "riscv-clint-checkpoint.S"], check=True)
    prefix = tmp / "riscv-clint-state"
    run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", clint_probe], 0,
        b"checkpoint saved", data=f"\x01cckpt {prefix}\nquit\n".encode())
    directory, = tmp.glob("riscv-clint-state_icount_*")
    restored = run([kernel, "-restore", directory], 0, b"K", stdout=True, data=b"")
    if restored.stdout != b"K":
        raise SystemExit(f"RISC-V CLINT checkpoint regression: {restored.stdout!r}")
    aia_probe = tmp / "riscv-aplic"
    subprocess.run([*cc, "-nostdlib", "-static", "-no-pie",
                    "-Wl,-Ttext=0x80001000,--build-id=none",
                    "-o", aia_probe, HERE / "riscv-aplic.S"], check=True)
    for clock in ((), ICOUNT_OPTIONS):
        output = run([kernel, *clock, "-m", "64M", "-kernel", aia_probe,
                      "-device", "virtio-rng-pci"], 0).stdout
        if output != b"K":
            raise SystemExit(f"RISC-V APLIC/IMSIC IRQ path failed: {output!r}")
    print("RISC-V AIA: UART, M/S delegation, interrupt files and direct MSI passed")
    for device in (["-device", "virtio-rng-mmio"], ["-device", "mi300x-mmio"], ["-device", "wormhole-mmio"],
                   ["-device", "ethos-u65-mmio"], ["-device", "virtio-rng-pci"]):
        unsupported = tmp / "blocked-state"
        run([kernel, *ICOUNT_OPTIONS, "-m", "64M", "-kernel", clint_probe, *device], 0,
            b"checkpoint does not support VirtIO devices, accelerators or PCIe",
            data=f"\x01cckpt {unsupported}\nquit\n".encode())
        if list(tmp.glob("blocked-state*")):
            raise SystemExit(f"blocked checkpoint created files with {device}")
