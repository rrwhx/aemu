#!/usr/bin/env python3
"""Check the advertised RVA23U64 environment, including access faults."""
from pathlib import Path
import signal
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import common as tcg

if len(sys.argv) != 2:
    sys.exit(f"usage: {sys.argv[0]} /path/to/aemu-riscv64")
emu = [Path(sys.argv[1]).resolve(), "--cpu", "rva23u64"]
here = Path(__file__).resolve().parent
cc = [*tcg.compiler("riscv64"), "-static", "-no-pie", "-nostdlib",
      "-mno-relax", "-msmall-data-limit=0", "-march=rv64gcv_zicbom_zicboz_zicbop"]
with tcg.workspace() as tmp:
    elf = Path(tmp) / "guest"
    subprocess.run([*cc, "-Os", "-fno-builtin", "-fno-stack-protector",
                    "-I", here.parents[2] / "linux-user/riscv", "-o", elf, here / "profile-env.c"],
                   check=True)
    subprocess.run([*emu, elf], check=True, timeout=10)
    for instruction, sig in [
        ("li a0,1; lr.d a1,(a0)", signal.SIGBUS),
        ("li a0,3; sc.w a1,a2,(a0)", signal.SIGBUS),
        ("li a0,5; amoadd.d a1,a2,(a0)", signal.SIGBUS),
        ("cbo.clean (zero)", signal.SIGSEGV),
        ("cbo.flush (zero)", signal.SIGSEGV),
        ("cbo.inval (zero)", signal.SIGSEGV),
        ("cbo.zero (zero)", signal.SIGSEGV),
        # vmand.mm requires vm=1. The adjacent vm=0 encoding is reserved.
        ("vsetivli zero,1,e8,m1,ta,ma; .word 0x6421a0d7", signal.SIGILL),
        # The RVA23U64 model does not expose Zalasr or debug-mode return.
        (".word 0x3400302f", signal.SIGILL),  # ld.aq (Zalasr)
        (".word 0x7b200073", signal.SIGILL),  # dret
        ("li a0,55; li a1,0x7000001; li a2,0; li a3,0; li a4,0; li a7,167; ecall; "
         "la t0,1f; li t1,0x0200000000000000; or t0,t0,t1; jr t0; 1:", signal.SIGSEGV),
    ]:
        code = f".text\n.globl _start\n_start: {instruction}\nli a7,93\nli a0,0\necall\n"
        subprocess.run([*cc, "-x", "assembler", "-o", elf, "-"],
                       input=code.encode(), check=True)
        proc = subprocess.run([*emu, elf], cwd=tmp, timeout=5)
        if proc.returncode != -sig:
            sys.exit(f"{instruction} returned {proc.returncode}, expected {-sig}")
    for parcel, prot, expected in ((0x8082, 1, 0), (0x0513, 1, -signal.SIGSEGV), (0x0513, 5, 7)):
        # C.RET fits in the first page. ADDI needs both halves to be executable.
        code = f"""
            .text
            .globl _start
        _start:
            la a0, second_page
            li a1, 4096
            li a2, {prot}
            li a7, 226
            ecall
            bnez a0, 1f
            la t0, first_parcel
            jalr t0
            li a7, 93
            ecall
        1:
            li a0, 255
            li a7, 93
            ecall
            .balign 4096
            .space 4094
        first_parcel:
            .half {parcel}
        second_page:
            .half 0x0070
            .half 0x8082
        """
        subprocess.run([*cc, "-x", "assembler", "-o", elf, "-"], input=code.encode(), check=True)
        proc = subprocess.run([*emu, elf], cwd=tmp, timeout=5)
        if proc.returncode != expected:
            sys.exit(f"page-end instruction {parcel:#x}, second page protection {prot}: "
                     f"got {proc.returncode}, expected {expected}")

    # Independent emulator processes use the same shared file. An AMO must
    # update it atomically even if readers coincide in different host threads.
    backing = Path(tmp) / "shared"
    with backing.open("w+b") as shared:
        shared.truncate(4096)
        for role in ("increment", "publish", "execute"):
            subprocess.run([*cc, f"-DSHARED_FD={shared.fileno()}", f"-Wl,-e,{role}",
                            "-o", Path(tmp) / role, here / "shared.S"], check=True)

        def guest(role):
            return subprocess.Popen([*emu, Path(tmp) / role], pass_fds=(shared.fileno(),))

        guests = [guest("increment") for _ in range(4)]
        statuses = [guest.wait(timeout=30) for guest in guests]
        if any(statuses) or int.from_bytes(shared.read(4), "little") != 400000:
            sys.exit("lost a shared-memory atomic update")
        shared.seek(0)
        for word in (0x00100513, 0x00008067):  # addi a0,zero,1 followed by ret
            shared.write(word.to_bytes(4, "little"))
        shared.flush()
        guests = [guest("publish"), guest("execute")]
        if any([proc.wait(timeout=30) for proc in guests]):
            sys.exit("inconsistent aligned instruction fetch")
print("RVA23U64 environment checks passed")
