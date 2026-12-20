import os
import shlex
import struct
import subprocess

from check_checkpoint import check_loongarch_checkpoint, check_loongarch_checkpoint_uart
from check_cpu import CPUHelp
from check_devices import check_virtio_options
from check_x86 import INTEL_MODELS
from frontend_common import ICOUNT_OPTIONS, ROOT, guest_toolchain, run


def check_cpu_help(emu, arch, user_mode, output, expected_models):
    help_info = CPUHelp(output)
    entries, catalog = help_info.entries, help_info.catalog
    default = {
        "i386": b"Haswell", "x86_64": b"Haswell",
        "aarch64": b"max" if user_mode else b"neoverse-n2",
        "loongarch64": b"la664", "riscv64": b"rva23u64",
    }[arch]
    if help_info.default != default or default not in entries:
        raise SystemExit(f"{emu}: unexpected default CPU {help_info.default!r}")
    if sorted(entries) != sorted(expected_models.encode().split()):
        raise SystemExit(f"{emu}: CPU help lists unexpected models: {output!r}")
    for name, (tags, details) in entries.items():
        limited = b"    System:" in details or b"    Security:" in details
        if bool(tags) != limited:
            raise SystemExit(f"{emu}: incorrect limitation marker for {name!r}")

    model, feature = {
        "i386": (b"max", b"avx2") if user_mode else (b"i686", b"sse2"),
        "x86_64": (b"Haswell", b"aes"),
        "aarch64": (b"cortex-a76", b"lse"),
        "loongarch64": (b"la664", b"lam_bh"),
        "riscv64": (b"rva23u64", b"b"),
    }[arch]
    extras = help_info.extras[model]
    if arch == "i386" and not user_mode:
        if feature not in help_info.baseline or extras != [b"none"]:
            raise SystemExit(f"{emu}: incorrect i686 baseline")
    elif feature not in extras:
        raise SystemExit(f"{emu}: CPU help omitted {feature!r} from {model!r}")

    if arch == "riscv64":
        if help_info.baseline != help_info.features[b"rv64gc"] or b"v" in help_info.baseline:
            raise SystemExit(f"{emu}: expected the scalar rv64gc baseline")
        tags, details = entries[b"rva23u64"]
        if not tags or b"    Security:" not in details or b"Zkt/Zvkt" not in details:
            raise SystemExit(f"{emu}: RVA23 limitations are unmarked")
        common = {b"v", b"b", b"zba", b"zbb", b"zbs", b"zic64b", b"supm"}
        timing = {b"zkt", b"zvkt"}
        if (not common <= set(extras) or (b"ssnpm" in extras) == user_mode or
                timing.intersection(extras) != (timing if user_mode else set())):
            raise SystemExit(f"{emu}: RVA23 mode differences are missing")
        if not user_mode and b"menvcfg/senvcfg" not in details:
            raise SystemExit(f"{emu}: missing RVA23 system configuration details")
        if b"  zbc (+/-)\n" not in catalog or b"-cpu MODEL,+NAME" not in catalog:
            raise SystemExit(f"{emu}: missing CPU feature override help")
    if arch == "aarch64":
        v8, v9 = (help_info.features[name] for name in (b"max-v8", b"max-v9"))
        if (v9 != help_info.features[b"max"] or not v8 < v9 or b"sve" not in v8 or
                {b"sme", b"sve2", b"cmpbr", b"f8cvt"} - (v9 - v8)):
            raise SystemExit(f"{emu}: inconsistent Armv8 and Armv9 profiles")
        if not {b"pauth", b"bti", b"sve", b"sme"}.issubset(help_info.toggles):
            raise SystemExit(f"{emu}: missing CPU switches")
        tags, details = entries[b"max"]
        if not tags or b"    System:" not in details or b"    Security:" not in details:
            raise SystemExit(f"{emu}: AArch64 max limitations are unmarked")
        if b"paca" not in details or b"  sve (+/-)\n" not in catalog:
            raise SystemExit(f"{emu}: AArch64 max features are incorrect")
    if arch in ("i386", "x86_64"):
        levels = {name.encode(): level for name, (_, level, _) in INTEL_MODELS.items()}
        if help_info.levels != levels or list(entries) != expected_models.encode().split():
            raise SystemExit(f"{emu}: unexpected Intel levels or preset order")
        if b"avx2" not in help_info.features[b"Haswell"] or b"avx2" in help_info.features[b"IvyBridge"]:
            raise SystemExit(f"{emu}: incorrect AVX2 boundary")


def check_cmdline_help(arch, help_text):
    pc = "console=ttyS0,115200 earlycon=uart8250,io,0x3f8,115200"
    board = {
        "i386": pc, "x86_64": pc,
        "aarch64": "console=ttyAMA0 earlycon",
        "loongarch64": "console=ttyS0 earlycon=uart8250,mmio,0x1fe001e0,115200 swiotlb=64",
        "riscv64": "console=ttyS0 earlycon=sbi swiotlb=64",
    }[arch]
    common = "initcall_blacklist=trace_eval_init,raid6_select_algo,calibrate_xor_blocks pty.legacy_count=0"
    expected = f"{board} {common}"
    lines = [shlex.split(line) for line in help_text.decode().splitlines()
             if line.startswith("    -append ")]
    if lines != [["-append", expected]]:
        raise SystemExit(f"{arch}: unexpected default command line {lines!r}")
    return expected


def check_bzimage(kernel, arch, tmp, default):
    # Echo boot_params.hdr.cmd_line_ptr to COM1 in either flat mode.
    # Put it only at the protocol entry point of the selected target.
    setup = 1024
    image = bytearray(setup + 1024)
    image[0x1f1] = 1
    struct.pack_into("<I", image, 0x1f4, 1024 // 16)
    struct.pack_into("<H", image, 0x1fe, 0xaa55)
    image[0x201] = 0x6a
    image[0x202:0x206] = b"HdrS"
    struct.pack_into("<H", image, 0x206, 0x20c)
    image[0x211] = 1
    struct.pack_into("<I", image, 0x230, 2 << 20)
    image[0x236] = int(arch == "x86_64")
    struct.pack_into("<I", image, 0x238, 2047)
    struct.pack_into("<QI", image, 0x258, 16 << 20, 2 << 20)
    entry = setup + image[0x236] * 512
    code = bytes.fromhex("8bb628020000 66baf803 ac 84c0 7403 ee ebf8 66ba0406 66b80034 66ef f4")
    image[entry:entry + len(code)] = code
    path = tmp / f"{arch}.bzImage"
    boot = [kernel, "-m", "64M", "-kernel", path]
    path.write_bytes(image)
    initrd = tmp / f"{arch}.ramdisk"
    initrd.write_bytes(b"initrd")
    custom = "console=ttyS0 nokaslr rdinit=/init -- test"
    extra = 'quiet name="two words" -- init_arg1 init_arg2'
    for options, expected in (
        ([], default),
        (["-initrd", initrd], default),
        (["-initrd", initrd, "-append", custom], custom),
        (["--append="], ""),
        (["--append-extra", extra], f"{default} {extra}"),
        (["-append-extra", "-- init_arg1 init_arg2"], f"{default} -- init_arg1 init_arg2"),
        (["--append-extra=" + extra, "-a", "console=ttyS0"], f"console=ttyS0 {extra}"),
        (["-append", custom, "--append-extra", "more"], f"{custom} more"),
        (["-append", "", "--append-extra", extra], extra),
        (["--append-extra="], default),
    ):
        actual = run([*boot, *options], 0).stdout
        if actual != expected.encode():
            raise SystemExit(f"{arch}: wrong guest kernel command line {actual!r}")
    run([*boot, "-append", "x" * 2048], 1, b"boot header limit")
    run([*boot, "-append", "x" * 2046, "--append-extra", "yz"], 1, b"boot header limit")
    path.write_bytes(image[:-1])
    run(boot, 1, b"bzImage")
    image[0x236] ^= 1
    path.write_bytes(image)
    run(boot, 1, b"bzImage")
    image[0x236] ^= 1
    struct.pack_into("<I", image, 0x260, 63 << 20)
    path.write_bytes(image)
    run(boot, 1, b"does not fit")


def check_cli(user, kernel, arch, tmp):
    for emu in (user, kernel):
        run([emu, "-z"], 2, b"unrecognized option")
        for invalid in ("", "auto", "shift=auto", "shift=-1", "11", "1x", "shift=",
                        ",3", "2,", "0,,sleep=on", "0,shift=1", "0,sleep=true",
                        "0,sleep=on,sleep=off", "0,align=off", "rr=record", "sleep=on"):
            run([emu, "-icount", invalid], 2, b"icount")
        run([emu, "-icount", "3", "-icount", "2"], 2, b"duplicate -icount")
        for value in ("0", "shift=10", "sleep=off,shift=3", "1,sleep=on"):
            run([emu, f"--icount={value}", "--help"], 0, b"-icount", stdout=True)
    for bad in ("base=localtime", "base=2023-02-29", "2024-02-01", "base=2026-01-01T24:10:11",
                "base=2025-01-01,clock=vm"):
        run([kernel, "-rtc", bad, "-kernel", tmp / "missing"], 2, b"-rtc")
    run([kernel, "-rtc", "base=utc", "-restore", tmp], 2, b"RTC epoch")
    run([kernel, "-rtc", "base=2024-02-29", "-kernel", tmp / "missing"], 1, b"missing")
    system_models = {
        "i386": "i686 " + " ".join(INTEL_MODELS) + " max",
        "x86_64": "x86-64-v1 x86-64-v2 x86-64-v3 x86-64-v4 " + " ".join(INTEL_MODELS) + " max",
        "aarch64": ("cortex-a53 cortex-a57 cortex-a72 cortex-a55 cortex-a76 neoverse-n1 "
                    "neoverse-v1 cortex-a710 neoverse-n2 max-v8 max-v9 max"),
        "riscv64": "rv64gc sifive-u54 rva22u64 rva23u64 max",
        "loongarch64": "la464 la664",
    }[arch]
    kernel_format = {
        "i386": b"Linux vmlinux ELF", "x86_64": b"Linux vmlinux ELF",
        "aarch64": b"uncompressed Linux Image", "loongarch64": b"LoongArch Linux vmlinux ELF",
        "riscv64": b"OpenSBI fw_payload.elf, or Linux Image with -bios",
    }[arch]
    for emu in (user, kernel):
        for flag in ("-h", "-help", "--help"):
            help_text = run([emu, flag], 0, os.fsencode(emu), stdout=True).stdout
            if (b"-c tlb_mhit" in help_text) != (arch == "loongarch64" and emu == kernel):
                raise SystemExit(f"{emu} advertises incorrect availability for -c tlb_mhit")
            if (b"-L DIR" in help_text) != (emu == user):
                raise SystemExit(f"{emu} advertises incorrect availability for -L")
            if (b"-restore DIRECTORY" in help_text) != (emu == kernel):
                raise SystemExit(f"{emu} advertises incorrect availability for -restore DIRECTORY")
            if (b"-bios FILE" in help_text) != (arch == "riscv64" and emu == kernel):
                raise SystemExit(f"{emu} advertises incorrect availability for -bios")
            for item in (b"-initrd, -i FILE", b"-append-extra TEXT", kernel_format,
                         b"Default Linux command line", b"Ctrl+A c"):
                if (item in help_text) != (emu == kernel):
                    raise SystemExit(f"{emu} advertises incorrect availability for {item!r}")
            if emu == kernel and flag == "--help":
                default = check_cmdline_help(arch, help_text)
                if arch in ("x86_64", "i386"):
                    check_bzimage(kernel, arch, tmp, default)
            if (b"RAM (default 4 GiB" in help_text) != (emu == kernel):
                raise SystemExit(f"{emu} advertises an incorrect RAM default")
            for option in (b"-device MODEL", b"-device help", b"-device MODEL,help"):
                if (option in help_text) != (emu == kernel):
                    raise SystemExit(f"{emu} advertises incorrect availability for {option!r}")
            for old in (b"--hda", b"--hdb", b"--virtio-", b"-drive ", b"-netdev ", b"-fsdev "):
                if old in help_text:
                    raise SystemExit(f"{emu} advertises obsolete option {old!r}")
            if b"-monitor stdio" not in help_text:
                raise SystemExit(f"{emu} is missing -monitor stdio")
        for option in ("--unknown-option", "--mon", "-g", "-S", "--version"):
            error = run([emu, option], 2, f"unrecognized option '{option}'".encode()).stderr
            if b"Usage:" in error:
                raise SystemExit(f"{emu} printed full help for an unknown option")
        run([emu, "-d"], 2, b"-d requires ITEM")
        run([emu, "--help=value"], 2, b"--help takes no argument")
        logs = run([emu, "-d", "help"], 0, b"exec", stdout=True).stdout
        log_names = {line.split()[0] for line in logs.splitlines() if line.startswith(b"  ")}
        for name, supported in ((b"strace", emu == user), (b"virtio_blk", emu == kernel),
                                (b"gb100", emu == kernel), (b"gb100_cmd", emu == kernel),
                                (b"mmu", emu == kernel), (b"timer", emu == kernel),
                                (b"page", emu == kernel), (b"int", True),
                                (b"guest_errors", True), (b"unimp", True),
                                (b"ptw", emu == kernel and arch == "loongarch64"), (b"pcall", False)):
            if (name in log_names) != supported:
                raise SystemExit(f"{emu} advertises incorrect logging support for {name!r}")
        run([emu, "-monitor", "help"], 0, b"stdio", stdout=True)
        if emu == kernel:
            board = {"i386": "pc", "x86_64": "pc", "riscv64": "spike"}.get(arch, "virt")
            for flag in ("-M", "-machine"):
                run([emu, flag, "help"], 0, board.encode(), stdout=True)
                run([emu, flag, board, "-kernel", tmp / "missing"], 1, b"missing")
            run([emu, "-M", "missing"], 2, b"unsupported machine")
        else:
            run([emu, "-strace", tmp / "missing"], 1, b"missing")
        run([emu, "-monitor", "tcp"], 2, b"invalid monitor")
        run([emu], 2)
        expected_models = system_models
        for flag in ("-cpu", "--cpu"):
            output = run([emu, flag, "help"], 0, b"Available CPUs:", stdout=True).stdout
            check_cpu_help(emu, arch, emu == user, output, expected_models)
        removed = {
            "i386": ("x86-32",),
            "x86_64": ("x86-64", "x86_64", "amd64", "x86_64-v2", "x86_64-v3", "x86-64-v3-crypto"),
            "aarch64": ("aarch64-v8.0", "aarch64-v8.2", "cortex-a34", "cortex-a35",
                        "cortex-a73", "cortex-a75"),
            "loongarch64": ("la132", "max", "loongarch64", "la64v1.0", "la64v1.1",
                            "loongson-3a5000", "loongson-3a6000", "loongson-3c5000", "loongson-3c6000"),
            "riscv64": ("riscv64", "rv64", "rv64gcv", "rva23", "rv64-crypto"),
        }[arch]
        guest = [tmp / "missing"] if emu == user else ["-kernel", tmp / "missing"]
        if arch in ("i386", "x86_64"):
            removed += ("Westmere", "Broadwell", "Cascadelake-Server", "Icelake-Server", "SapphireRapids")
        if arch == "aarch64":
            for model in ("cortex-a53,+pauth", "neoverse-v1,+bti", "max-v8,+sme",
                          "neoverse-n2,sve-max-vq=2", "max,sme-max-vq=3",
                          "max,sve-max-vq=17", "max,sve-max-vq=0",
                          "max,-sve,sve-max-vq=4", "max,sme-max-vq=2,-sme"):
                run([emu, "-cpu", model, *guest], 2)
        for name in removed:
            run([emu, "-cpu", name, *guest], 2, f"CPU '{name}'".encode())
        old_help = run([emu, "-cpu", expected_models.split()[0] + ",help", *guest], 2)
        if b"Available CPUs:" in old_help.stdout:
            raise SystemExit(f"{emu}: accepts per-model CPU help")
    for model in ("mi300x", "wormhole", "ethos-u65", "b200", "nvme", "virtio-blk-device",
                  "virtio-balloon-mmio", "virtio-balloon-pci",
                  "nvme-mmio", "gb100-mmio", "ethos-u65-pci"):
        run([kernel, "-device", model], 2, b"unknown device")
    run([kernel, "--device=driver=virtio-blk-pci,?"], 0, b"file=FILE", stdout=True)
    run([kernel, "-device", "gb100-pci,help"], 0, b"vram=SIZE[M|G]", stdout=True)
    run([kernel, "-device", "virtio-9p-mmio,help"], 0, b"path=DIR", stdout=True)
    run([kernel, "-device", "nvme-pci,help"], 0, b"serial=", stdout=True)
    run([kernel, "-device", "virtio-net-pci,help"], 0, b"fd=FD", stdout=True)
    run([kernel, "-device", "virtio-rng-mmio,help"], 0, b"no properties", stdout=True)
    for spec, error in (("nvme-pci", b"requires file="), ("nvme-pci,file=", b"requires a value"),
                        ("nvme-pci,file=x,readonly=no", b"expects readonly"),
                        ("nvme-pci,file=x,format=vmdk", b"expects format="),
                        ("nvme-pci,file=x,format=raw,backing=on", b"cannot combine"),
                        ("nvme-pci,file=x,snapshot=yes", b"expects snapshot="),
                        ("virtio-blk-pci,file=x,readonly=on,snapshot=on", b"cannot combine"),
                        ("virtio-blk-pci,file=x,format=auto,format=qcow2", b"duplicate key"),
                        ("b200-pci,vram=2G", b"takes no properties"),
                        ("gb100-pci,vram=511M", b"expects vram="),
                        ("gb100-pci,vram=257G", b"expects vram="),
                        ("gb100-pci,vram=1T", b"invalid VRAM size"),
                        ("gb100-pci,vram=2G,vram=4G", b"duplicate key"),
                        ("virtio-9p-pci,path=dir", b"requires mount_tag="),
                        ("virtio-rng-pci,x=1", b"takes no properties"),
                        ("virtio-blk-pci,file=a,file=b", b"duplicate key"),
                        ("unknown", b"unknown device")):
        run([kernel, "-device", spec], 2, error)
    run([kernel, *(["-device", "virtio-rng-pci"] * 32)], 2, b"too many PCI devices")
    run([kernel, "-restore", tmp, "-device", "nvme-pci,file=disk"], 2, b"PCIe")
    run([user, "-device", "mi300x-mmio"], 2, b"unavailable")
    run([kernel, "-restore", tmp, "-device", "wormhole-mmio"], 2, b"accelerators")
    check_virtio_options(kernel, tmp)
    for spelling in ("-kernel", "--kernel"):
        run([kernel, f"{spelling}={tmp / 'missing'}"], 1, b"missing")
    run([kernel, "--ker", tmp / "missing"], 2, b"unrecognized option '--ker'")
    run([kernel, "-icount", "0", "-k", tmp / "missing"], 1, b"missing")
    run([user, "-restore", tmp], 2)
    run([kernel, "-restore", tmp, "--append-extra", "quiet"], 2, b"require -kernel")
    run([kernel, "--append-extra"], 2, b"requires TEXT")
    run([user, "--append-extra", "quiet"], 2, b"unrecognized option")
    run([kernel, "-kernel", tmp / "missing", "-append", "x" * 4094,
         "--append-extra", "y"], 2, b"kernel command line too long")
    run([kernel, "--restore", tmp], 1, b"cannot read checkpoint")
    run([kernel, "-restore", tmp, "-cpu", system_models.split()[0]],
        1, b"cannot read checkpoint")
    run([kernel, "-cpu", "invalid-model", "-kernel", tmp / "missing"], 2, b"CPU 'invalid-model'")
    old_checkpoint = tmp / "checkpoint.bin"
    for magic in (b"AEMUCP15", b"AEMUCP32", b"AEMUCP33", b"AEMUCP34",
                  b"AEMUCP35", b"AEMUCP36", b"AEMUCP37", b"AEMUCP38", b"AEMUCP39",
                  b"AEMUCP40", b"AEMUCP41", b"AEMUCP43"):
        old_checkpoint.write_bytes(magic)
        run([kernel, "--restore", tmp], 1, b"unsupported checkpoint format")
    old_checkpoint.unlink()
    run([kernel, "-kernel", tmp / "missing", "-restore", tmp], 2, b"choose -kernel")
    run([kernel, "-restore", tmp, "-device", "virtio-rng-mmio"], 2, b"restore does not support VirtIO")
    run([kernel, "-s", "-kernel", tmp / "missing"], 2)
    run([kernel, "-icount", "0", "-d", "virtio_blk,exec", "-kernel", tmp / "missing"], 1, b"missing")
    if arch in ("loongarch64", "riscv64"):
        run([user, "-c", "tlb_mhit", tmp / "missing"], 2)
        for flag in ("out_asm", "in_asm", "op", "op_opt", "op_ind", "nochain"):
            run([user, "-d", flag, tmp / "missing"], 2)
            run([kernel, "-d", flag, "-k", tmp / "missing"], 2)
        run([user, "-d", "exec", tmp / "missing"], 1, b"missing")
    if arch == "riscv64":
        run([kernel, "-c", "tlb_mhit", "-k", tmp / "missing"], 2)
        run([kernel, "-restore", tmp, "-bios", tmp / "missing"], 2, b"-bios requires -kernel")
        run([kernel, "-m", "2M", "-bios", tmp / "missing", "-kernel", tmp / "missing"],
            2, b"OpenSBI, Linux and the device tree do not fit in RAM")
        run([kernel, "--bios", tmp / "missing", "-k", tmp / "missing"], 1, b"missing")
        run([kernel, "-bios", tmp / "missing", "-kernel", tmp / "missing"], 1, b"missing")
        _, cc = guest_toolchain(arch)
        probes = ROOT / "tests/tcg/riscv64"
        for name, march, options, expected in (
            ("system-counters", "rv64gc", ["-icount", "0"], b"AEMU_FIXED_COUNTERS_OK"),
            ("system-bus", "rv64gcv", [], b"AEMU_BUS_FAULTS_OK"),
            ("system-pmp", "rv64gc", [], b"AEMU_PMP_OK"),
        ):
            probe = tmp / name
            subprocess.run([*cc, f"-march={march}", "-mabi=lp64d", "-nostdlib", "-static",
                            "-fno-pie", "-no-pie", "-Wl,--no-relax",
                            "-T", probes / "system-probe.lds",
                            "-o", probe, probes / f"{name}.S"], check=True)
            boot = ["-m", "64M", "-kernel", probe]
            run([kernel, *options, *boot], 0, expected, stdout=True)
            if name == "system-counters":
                run([kernel, *ICOUNT_OPTIONS, *boot], 0, expected, stdout=True)
    if arch == "loongarch64":
        run([kernel, "-c", "tlb_mhit", "-k", tmp / "missing"], 1, b"missing")
        run([user, "-n", tmp / "missing"], 2)
        run([kernel, "-n", "-k", tmp / "missing"], 2)
        for opt, value in (("-append", "console=ttyS0"), ("-initrd", tmp / "initrd")):
            run([kernel, "-restore", tmp, opt, value], 2, b"require -kernel")
        run([kernel, "-restore", tmp, "-w"], 2, b"Use -w with -kernel")
        for opt in ("--ckpt-mem", "--ckpt-cpu"):
            run([kernel, opt, "unused", "-kernel", tmp], 2)
        check_loongarch_checkpoint(kernel, tmp)
        check_loongarch_checkpoint_uart(kernel, tmp)
    run([user, "--cpu", "invalid-model", tmp / "missing"], 2)
    run([user, "-m", "256M", "unused"], 2)
    run([user, "-d", "invalid-logmask", "unused"], 2)
    for size in ("0", "-1", "4K", "12MB", "18446744073709551616G", "size=",
                 "size=0", "size=1G,slots=1"):
        run([kernel, "-m", size, "-k", tmp / "missing"], 2, b"RAM")
    for size in ("256M", "1G", "256", "size=256", "size=1G"):
        run([kernel, "-m", size, "-k", tmp / "missing"], 1, b"missing")
    run([kernel, "-m", "size=256M", "-append", "-device",
         "-initrd", tmp / "initrd", "-kernel", tmp / "missing"], 1, b"missing")
    run([kernel, "-k", tmp / "missing", "extra"], 2)
