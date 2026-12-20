import ctypes
import signal
import struct

from frontend_common import HERE, guest_toolchain, run


def check_core_libraries(build_dir, tmp, targets):
    class Result(ctypes.Structure):
        _fields_ = [("instructions", ctypes.c_uint64), ("pc", ctypes.c_uint64),
                    ("stop", ctypes.c_uint32)]

    class Syscall(ctypes.Structure):
        _fields_ = [("number", ctypes.c_uint64), ("args", ctypes.c_uint64 * 6),
                    ("resume_pc", ctypes.c_uint64), ("abi", ctypes.c_uint32)]

    class ExceptionInfo(ctypes.Structure):
        _fields_ = [("pc", ctypes.c_uint64), ("resume_pc", ctypes.c_uint64),
                    ("code", ctypes.c_uint64), ("address", ctypes.c_uint64),
                    ("source", ctypes.c_uint32), ("address_space", ctypes.c_uint32)]

    # Add one to the first argument, store it through the second, then halt.
    programs = {
        "i386": (bytes.fromhex("83c0018901f4"), 0, 1, 4),
        "x86_64": (bytes.fromhex("4883c001488901f4"), 0, 1, 8),
        "aarch64": (struct.pack("<III", 0x91000400, 0xf9000020, 0xd503207f), 0, 1, 8),
        "riscv64": (struct.pack("<III", 0x00150513, 0x00a5b023, 0x10500073), 10, 11, 8),
        "loongarch64": (struct.pack("<III", 0x02c00484, 0x29c000a4, 0x06488000), 4, 5, 8),
    }
    clock_reads = {
        "i386": bytes.fromhex("0f31"), "x86_64": bytes.fromhex("0f31"),
        "aarch64": struct.pack("<I", 0xd53be040),       # mrs x0, cntvct_el0
        "riscv64": struct.pack("<I", 0xc0002573),       # rdcycle a0
        "loongarch64": struct.pack("<I", 0x00006804),   # rdtime.d $r4, $r0
    }
    BUDGET, HALTED, EXCEPTION, _, FAULT, SYSCALL = range(6)
    PC = 32
    handle, word = ctypes.c_void_p, ctypes.c_uint64

    class RegInfo(ctypes.Structure):
        _fields_ = [("name", ctypes.c_char * 24), ("size", ctypes.c_uint32), ("writable", ctypes.c_bool)]

    def check_registers(lib, core, arch, mode):
        if arch in ("i386", "x86_64"):
            # FLD1 rotates TOP. ST0 must follow the logical stack, and a
            # write into an empty physical slot must set its abridged tag.
            data = ctypes.create_string_buffer(10)
            one = struct.pack("<QH", 1 << 63, 0x3fff)
            code = bytes.fromhex("d9 e8")
            if not (lib.aemu_core_write_ram(core, 0, code, len(code)) and
                    lib.aemu_core_run(core, 1).stop == BUDGET and
                    lib.aemu_core_read_register(core, b"st0", data, 10) and data.raw == one and
                    lib.aemu_core_write_register(core, b"st1", one, 10) and
                    lib.aemu_core_read_register(core, b"ftw", data, 1) and data.raw[0] == 0x81):
                raise SystemExit(f"{arch} {mode}: incorrect x87 TOP or tag view")
        banks = []
        for group in range(4):
            records = {}
            for index in range(256):
                reg = RegInfo()
                if not lib.aemu_core_reg_info(core, group, index, ctypes.byref(reg)):
                    break
                value = ctypes.create_string_buffer(reg.size)
                if (not reg.name or not reg.size or reg.name in records or
                        not lib.aemu_core_read_register(core, reg.name, value, reg.size) or
                        lib.aemu_core_read_register(core, reg.name, value, reg.size - 1)):
                    raise SystemExit(f"{arch} {mode}: invalid register {group}/{index} {reg.name!r}")
                if group == 3:
                    if reg.writable or lib.aemu_core_write_register(core, reg.name, value, reg.size):
                        raise SystemExit(f"{arch} {mode}: control write accepted {reg.name!r}")
                else:
                    sample = bytes((i + 3) & 255 for i in range(reg.size))
                    if (not reg.writable or
                            lib.aemu_core_write_register(core, reg.name, sample, reg.size - 1) or
                            not lib.aemu_core_write_register(core, reg.name, sample, reg.size) or
                            not lib.aemu_core_read_register(core, reg.name, value, reg.size)):
                        raise SystemExit(f"{arch} {mode}: write failed for {reg.name!r}")
                    zero = group == 0 and not index and arch in ("loongarch64", "riscv64")
                    if value.raw != (bytes(reg.size) if zero else sample):
                        raise SystemExit(f"{arch} {mode}: bad round trip for {reg.name!r}")
                records[reg.name] = reg.size
            if not records or index == 255:
                raise SystemExit(f"{arch} {mode}: invalid register bank {group}")
            banks.append(records)
        wide, size, narrow = {
            "i386": (b"ymm0", 32, b"xmm0"), "x86_64": (b"ymm0", 32, b"xmm0"),
            "aarch64": (b"z0", None, b"d0"), "riscv64": (b"v0", 32, None),
            "loongarch64": (b"vr0", 16, b"f0"),
        }[arch]
        vectors = banks[2]
        if wide not in vectors or (size and vectors[wide] != size) or (
                arch == "loongarch64" and b"xr0" in vectors):
            raise SystemExit(f"{arch} {mode}: wrong vector configuration {vectors}")
        if narrow:
            size = vectors[wide]
            sample = bytes(range(size))
            length = banks[1].get(narrow) or vectors[narrow]
            value = ctypes.create_string_buffer(length)
            if (not lib.aemu_core_write_register(core, wide, sample, size) or
                    not lib.aemu_core_read_register(core, narrow, value, length) or
                    value.raw != sample[:length]):
                raise SystemExit(f"{arch} {mode}: alias {wide!r}/{narrow!r} mismatch")
        if lib.aemu_core_read_register(core, b"unknown", ctypes.byref(word()), 8):
            raise SystemExit(f"{arch} {mode}: unknown register accepted")
        if not lib.aemu_core_reset(core):
            raise SystemExit(f"{arch} {mode}: reset after register access failed")

    def load_core(arch, mode):
        lib = ctypes.CDLL(str((build_dir / f"libaemu-{mode}-{arch}.so").resolve()))
        lib.aemu_core_architecture.restype = ctypes.c_char_p
        lib.aemu_core_mode.restype = ctypes.c_int
        lib.aemu_core_create.argtypes = [ctypes.c_size_t]
        lib.aemu_core_create.restype = handle
        lib.aemu_core_create_with_cpu.argtypes = [ctypes.c_size_t, ctypes.c_char_p,
                                                  ctypes.c_char_p, ctypes.c_size_t]
        lib.aemu_core_create_with_cpu.restype = handle
        lib.aemu_core_reset.argtypes = [handle]
        lib.aemu_core_reset.restype = ctypes.c_bool
        lib.aemu_core_destroy.argtypes = [handle]
        lib.aemu_core_destroy.restype = None
        lib.aemu_core_write_ram.argtypes = [handle, word, ctypes.c_void_p, ctypes.c_size_t]
        lib.aemu_core_write_ram.restype = ctypes.c_bool
        lib.aemu_core_read_ram.argtypes = lib.aemu_core_write_ram.argtypes
        lib.aemu_core_read_ram.restype = ctypes.c_bool
        lib.aemu_core_write_reg.argtypes = [handle, ctypes.c_uint, word]
        lib.aemu_core_write_reg.restype = ctypes.c_bool
        lib.aemu_core_read_reg.argtypes = [handle, ctypes.c_uint, ctypes.POINTER(word)]
        lib.aemu_core_read_reg.restype = ctypes.c_bool
        lib.aemu_core_reg_info.argtypes = [handle, ctypes.c_uint, ctypes.c_uint, ctypes.POINTER(RegInfo)]
        lib.aemu_core_reg_info.restype = ctypes.c_bool
        for transfer in (lib.aemu_core_read_register, lib.aemu_core_write_register):
            transfer.argtypes = [handle, ctypes.c_char_p, ctypes.c_void_p, ctypes.c_size_t]
            transfer.restype = ctypes.c_bool
        lib.aemu_core_run.argtypes = [handle, word]
        lib.aemu_core_run.restype = Result
        lib.aemu_core_get_syscall.argtypes = [handle, ctypes.POINTER(Syscall)]
        lib.aemu_core_get_syscall.restype = ctypes.c_bool
        lib.aemu_core_get_exception.argtypes = [handle, ctypes.POINTER(ExceptionInfo)]
        lib.aemu_core_get_exception.restype = ctypes.c_bool

        if lib.aemu_core_architecture() != arch.encode():
            raise SystemExit(f"core library reported the wrong architecture for {arch}")
        if lib.aemu_core_mode() != (mode == "user"):
            raise SystemExit(f"core library reported the wrong execution mode for {arch}")
        model = {"i386": b"Haswell,+aes", "x86_64": b"Haswell,+aes",
                 "loongarch64": b"la664,-lasx", "riscv64": b"max,vlen=256",
                 "aarch64": b"max,+sve"}[arch]
        create = lib.aemu_core_create_with_cpu
        error = ctypes.create_string_buffer(128)
        for invalid in (b"no-such-model", model + b",+bad-feature", model + b",vlen=3"):
            if create(0x4000, invalid, error, len(error)) or not error.value:
                raise SystemExit(f"{arch} {mode}: invalid CPU accepted or no error for {invalid}")
        if arch in ("i386", "x86_64"):
            # A flat core has no board. Its target default must be applied
            # on both creation and reset, including the actual CPUID signature.
            core = lib.aemu_core_create(0x4000)
            try:
                signature = word()
                for _ in range(2):
                    if not (core and lib.aemu_core_write_ram(core, 0, b"\x0f\xa2", 2) and
                            lib.aemu_core_write_reg(core, 0, 1) and
                            lib.aemu_core_run(core, 1).stop == BUDGET and
                            lib.aemu_core_read_reg(core, 0, ctypes.byref(signature)) and
                            signature.value == 0x306c4 and lib.aemu_core_reset(core)):
                        raise SystemExit(f"{arch} {mode}: flat core default is not Haswell")
            finally:
                lib.aemu_core_destroy(core)
        core = create(0x4000, model, error, len(error))
        if not core or error.value:
            raise SystemExit(f"{arch} {mode}: CPU configuration failed: {error.value!r}")
        try:
            check_registers(lib, core, arch, mode)
            reg = programs[arch][1]
            before, after, data = word(), word(), word()
            if not (lib.aemu_core_read_reg(core, reg, ctypes.byref(before)) and
                    lib.aemu_core_write_reg(core, reg, 77) and
                    lib.aemu_core_write_ram(core, 0x1000, ctypes.byref(word(91)), 8) and
                    all(lib.aemu_core_reset(core) for _ in range(8)) and
                    lib.aemu_core_read_reg(core, reg, ctypes.byref(after)) and
                    lib.aemu_core_read_ram(core, 0x1000, ctypes.byref(data), 8) and
                    before.value == after.value and data.value == 91):
                raise SystemExit(f"{arch} {mode}: reset lost RAM or failed to reset the CPU")
        finally:
            lib.aemu_core_destroy(core)
        return lib

    def check_decode_replay(lib, arch, mode):
        probes = {
            # Repeat the instruction, then change the bytes at the same PC.
            "i386": (0, ((0x01c083, 3, 1), (0x07c083, 3, 7))),
            "x86_64": (0, ((0x01c08348, 4, 1), (0x07c08348, 4, 7))),
            "aarch64": (0, ((0xd503233f, 4, 0), (0x91001c00, 4, 7))),  # PACIASP
            "loongarch64": (4, ((0x02c00484, 4, 1), (0x02c01c84, 4, 7))),
            "riscv64": (10, ((0x00001017, 4, 0), (0x051d, 2, 7))),  # LPAD, C.ADDI
        }
        register, cases = probes[arch]
        core = lib.aemu_core_create(0x4000)
        value = word()

        def run_probe(pc, instruction, size, increment):
            code = instruction.to_bytes(size, "little")
            if not core or not lib.aemu_core_write_ram(core, pc, code, size):
                raise SystemExit(f"cannot write {arch} {mode} decode probe")
            for initial in (31, 63):
                if not (lib.aemu_core_write_reg(core, register, initial)
                        and lib.aemu_core_write_reg(core, PC, pc)):
                    raise SystemExit(f"cannot initialize {arch} {mode} decode probe")
                result = lib.aemu_core_run(core, 1)
                if ((result.stop, result.instructions, result.pc) != (BUDGET, 1, pc + size)
                        or not lib.aemu_core_read_reg(core, register, ctypes.byref(value))
                        or value.value != initial + increment):
                    raise SystemExit(f"{arch} {mode} replay mismatch for {instruction:#x} at {pc:#x}")

        def check_branch_pc():
            # Branch to self while the register is zero, then fall through
            # from the very same instruction after changing the register.
            branches = {
                "i386": (1, [bytes.fromhex("e3fe")]),    # JECXZ
                "x86_64": (1, [bytes.fromhex("e3fe")]),  # JRCXZ
                "aarch64": (0, [struct.pack("<I", 0xb4000000)]),    # CBZ X0
                "loongarch64": (4, [struct.pack("<I", 0x40000080)]),  # BEQZ r4
                "riscv64": (10, [struct.pack("<H", 0xc101),         # C.BEQZ a0
                                 struct.pack("<I", 0x00050063)]),   # BEQ a0, zero
            }
            reg, encodings = branches[arch]
            pc = 0x1ffe if arch in ("i386", "x86_64", "riscv64") else 0x1ffc
            for code in encodings:
                if not (lib.aemu_core_write_ram(core, pc, code, len(code))
                        and lib.aemu_core_write_reg(core, PC, pc)):
                    raise SystemExit(f"cannot install {arch} {mode} branch probe")
                for initial, budget, expected in ((0, 5, pc), (1, 1, pc + len(code))):
                    if not lib.aemu_core_write_reg(core, reg, initial):
                        raise SystemExit(f"cannot initialize {arch} {mode} branch probe")
                    result = lib.aemu_core_run(core, budget)
                    if (result.stop, result.instructions, result.pc) != (BUDGET, budget, expected):
                        raise SystemExit(f"{arch} {mode} branch {code.hex()} ended at {result.pc:#x}")

        def check_link_pc():
            # Read the old jump target before overwriting the same register with the link.
            probes = {
                "aarch64": [(30, struct.pack("<I", 0xd63f03c0))],     # BLR X30
                "loongarch64": [(4, struct.pack("<I", 0x4c000084))],  # JIRL r4,r4,0
                "riscv64": [(1, struct.pack("<H", 0x9082)),           # C.JALR ra
                            (10, struct.pack("<I", 0x00050567))],     # JALR a0,0(a0)
            }
            pc = 0x180
            for reg, code in probes.get(arch, ()):
                if not lib.aemu_core_write_ram(core, pc, code, len(code)):
                    raise SystemExit(f"cannot install {arch} {mode} link probe")
                for target in (pc, pc + 0x10):
                    if not (lib.aemu_core_write_reg(core, reg, target)
                            and lib.aemu_core_write_reg(core, PC, pc)):
                        raise SystemExit(f"cannot initialize {arch} {mode} link probe")
                    result = lib.aemu_core_run(core, 1)
                    if ((result.stop, result.instructions, result.pc) != (BUDGET, 1, target)
                            or not lib.aemu_core_read_reg(core, reg, ctypes.byref(value))
                            or value.value != pc + len(code)):
                        raise SystemExit(f"{arch} {mode} link or jump target mismatch")

                if arch not in ("loongarch64", "aarch64"):
                    continue
                bad = pc + 1
                fault = FAULT if arch == "loongarch64" else EXCEPTION
                info = ExceptionInfo()
                for budget in (1, 2):
                    lib.aemu_core_write_reg(core, reg, bad)
                    lib.aemu_core_write_reg(core, PC, pc)
                    result = lib.aemu_core_run(core, budget)
                    if budget == 1:
                        if ((result.stop, result.instructions, result.pc) != (BUDGET, 1, bad)
                                or lib.aemu_core_get_exception(core, ctypes.byref(info))):
                            raise SystemExit(f"{arch} {mode} fetched past the budget")
                        if lib.aemu_core_run(core, 0).stop != BUDGET:
                            raise SystemExit(f"{arch} {mode} zero budget triggered a fetch")
                        result = lib.aemu_core_run(core, 1)
                    if ((result.stop, result.instructions, result.pc) != (fault, budget - 1, bad)
                            or not lib.aemu_core_get_exception(core, ctypes.byref(info))
                            or (info.pc, info.resume_pc, info.address) != (bad, bad, bad)
                            or not lib.aemu_core_read_reg(core, reg, ctypes.byref(value))
                            or value.value != pc + len(code)):
                        raise SystemExit(f"{arch} {mode} wrong fault after unaligned branch")

                # A debugger can redirect the next fetch before the bad PC is used.
                lib.aemu_core_write_reg(core, reg, bad)
                lib.aemu_core_write_reg(core, PC, pc)
                if lib.aemu_core_run(core, 1).stop != BUDGET:
                    raise SystemExit(f"{arch} {mode} could not stop before redirect")
                lib.aemu_core_write_reg(core, PC, pc)
                result = lib.aemu_core_run(core, 1)
                if ((result.stop, result.instructions, result.pc) != (BUDGET, 1, pc + len(code))
                        or lib.aemu_core_get_exception(core, ctypes.byref(info))):
                    raise SystemExit(f"{arch} {mode} retained a stale fetch fault after redirect")

        def check_memory_replay():
            pc = 0x180
            code = bytes.fromhex("0fbf4451fe")  # movsx eax, word [ecx + edx*2 - 2]
            width = 32
            if arch == "x86_64":
                code = b"\x48" + code
                width = 64

            for address, data in ((pc, code), (0x802, b"\x01\x80"), (0xa08, b"\x34\x12")):
                if not lib.aemu_core_write_ram(core, address, data, len(data)):
                    raise SystemExit(f"cannot write {arch} {mode} memory replay probe")
            # Reuse the same decoded instruction with different live registers and addresses.
            for base, index, expected in ((0x800, 2, (1 << width) - 0x7fff),
                                          (0xa00, 5, 0x1234), (0x5800, 2, None)):
                for reg, initial in ((1, base), (2, index), (PC, pc)):
                    if not lib.aemu_core_write_reg(core, reg, initial):
                        raise SystemExit(f"cannot initialize {arch} {mode} memory replay probe")
                result = lib.aemu_core_run(core, 1)
                if expected is None:
                    info = ExceptionInfo()
                    if ((result.stop, result.instructions, result.pc) != (FAULT, 0, pc)
                            or not lib.aemu_core_get_exception(core, ctypes.byref(info))
                            or info.address != base + 2 * index - 2):
                        raise SystemExit(f"{arch} {mode} replay did not report the data fault")
                elif ((result.stop, result.instructions, result.pc) != (BUDGET, 1, pc + len(code))
                        or not lib.aemu_core_read_reg(core, 0, ctypes.byref(value))
                        or value.value != expected):
                    raise SystemExit(f"{arch} {mode} replay used the wrong memory operand")

        def check_register_replay():
            pc = 0x200

            def probe(code, inputs, reg, expected):
                if not lib.aemu_core_write_ram(core, pc, code, len(code)):
                    raise SystemExit(f"cannot write {arch} {mode} register probe")
                for _ in range(2):
                    for index, initial in (*inputs, (PC, pc)):
                        if not lib.aemu_core_write_reg(core, index, initial):
                            raise SystemExit(f"cannot initialize {arch} {mode} register probe")
                    result = lib.aemu_core_run(core, 1)
                    if ((result.stop, result.instructions, result.pc) != (BUDGET, 1, pc + len(code))
                            or not lib.aemu_core_read_reg(core, reg, ctypes.byref(value))
                            or value.value != expected):
                        raise SystemExit(f"{arch} {mode} register {reg} mismatch for {code.hex()}")

            if arch in ("i386", "x86_64"):
                # Partial writes preserve the upper bits. A dword write clears them.
                upper = 1 << 48 if arch == "x86_64" else 0
                inputs = ((0, upper | 0x1234ab37), (1, 0x12b5), (4, 0x3ad6))
                probe(bytes.fromhex("88e1"), inputs, 1, 0x12ab)                 # mov cl, ah
                probe(bytes.fromhex("88cc"), inputs, 0, upper | 0x1234b537)     # mov ah, cl
                probe(bytes.fromhex("6689c8"), inputs, 0, upper | 0x123412b5)   # mov ax, cx
                probe(bytes.fromhex("89c8"), inputs, 0, 0x12b5)                 # mov eax, ecx
                probe(bytes.fromhex("0fb6c4"), inputs, 0, 0xab)                 # movzx eax, ah
                if arch == "x86_64":
                    probe(bytes.fromhex("4088e1"), inputs, 1, 0x12d6)           # mov cl, spl
                    probe(bytes.fromhex("4088cc"), inputs, 4, 0x3ab5)           # mov spl, cl
                return

            if arch == "aarch64":
                # Encoding 31 selects WSP or XZR according to the instruction.
                inputs = ((31, 0x12347fffffff), (0, 42))
                probe(struct.pack("<I", 0x110007ff), inputs, 31, 0x80000000)    # add wsp, wsp, #1
                probe(struct.pack("<I", 0xaa1f03e0), inputs, 0, 0)              # mov x0, xzr
                base, load = 0, 0xf940001f  # ldr xzr, [x0]
            else:
                # ADDIW / ADDI.W reads the old destination and sign-extends the result.
                base, add, load = {
                    "riscv64": (10, 0x0015051b, 0x00053003),      # ld x0, 0(a0)
                    "loongarch64": (4, 0x02800484, 0x28c00080),  # ld.d $zero, $a0, 0
                }[arch]
                probe(struct.pack("<I", add), ((base, 0x12347fffffff),), base, 0xffffffff80000000)
                # Attempt to write a0 + 1 to zero, then use zero as a source.
                discard, read_zero = {
                    "riscv64": (0x00150013, 0x00100513),      # addi
                    "loongarch64": (0x02c00480, 0x02c00404),  # addi.d
                }[arch]
                probe(struct.pack("<I", discard), ((base, 42),), 0, 0)
                probe(struct.pack("<I", read_zero), (), base, 1)

            # Discarding a load result must still perform the access. Warm the
            # decoder with a valid address, then change only the base register.
            code = struct.pack("<I", load)
            if arch == "aarch64":
                probe(code, ((base, 0x800), (31, 0x1000)), 31, 0x1000)
            else:
                probe(code, ((base, 0x800),), base, 0x800)
            if not (lib.aemu_core_write_reg(core, base, 0x5800)
                    and lib.aemu_core_write_reg(core, PC, pc)):
                raise SystemExit(f"cannot initialize {arch} {mode} load probe")
            result = lib.aemu_core_run(core, 1)
            info = ExceptionInfo()
            if ((result.stop, result.instructions, result.pc) != (FAULT, 0, pc)
                    or not lib.aemu_core_get_exception(core, ctypes.byref(info))
                    or info.address != 0x5800):
                raise SystemExit(f"{arch} {mode} load to the zero register lost a fault")

        try:
            check_branch_pc()
            check_link_pc()
            for instruction, size, increment in cases:
                run_probe(0x100, instruction, size, increment)
                if arch in ("i386", "x86_64", "riscv64"):
                    run_probe(0x1ffe, instruction, size, increment)
                    run_probe(0x4000 - size, instruction, size, increment)
            if arch in ("i386", "x86_64"):
                check_memory_replay()
            check_register_replay()
        finally:
            lib.aemu_core_destroy(core)

    def check_exception(lib, arch, mode):
        cpu_source, signal_source, access_source = 1, 2, 3
        no_address, virtual, physical, port = range(4)
        variants = {
            "i386": (bytes.fromhex("0f0b"), 6),
            "x86_64": (bytes.fromhex("0f0b"), 6),
            "aarch64": (bytes(4), 0x02000000),
            "loongarch64": (bytes(4), 0xd),
            "riscv64": (bytes(4), 2),
        }
        instruction, code = variants[arch]
        entry = 0x100
        source = cpu_source
        if mode == "user" and arch in ("i386", "x86_64", "aarch64"):
            source, code = signal_source, signal.SIGILL
        core = lib.aemu_core_create(0x4000)
        info = ExceptionInfo()

        def run_probe(insn, pc, stop, reason, raw_code, space, address=0, resume_pc=None):
            resume_pc = pc if resume_pc is None else resume_pc
            if (not lib.aemu_core_write_ram(core, pc, insn, len(insn))
                    or not lib.aemu_core_write_reg(core, PC, pc)):
                raise SystemExit(f"cannot initialize {arch} {mode} exception probe")
            result = lib.aemu_core_run(core, 1)
            if ((result.stop, result.pc, result.instructions) != (stop, resume_pc, 0)
                    or not lib.aemu_core_get_exception(core, ctypes.byref(info))
                    or (info.source, info.code, info.address_space, info.address, info.pc,
                        info.resume_pc) != (reason, raw_code, space, address, pc, resume_pc)):
                raise SystemExit(f"incorrect exception metadata for {arch} {mode} at {pc:#x}")

        try:
            if not core or lib.aemu_core_get_exception(core, ctypes.byref(info)):
                raise SystemExit(f"unexpected initial exception metadata for {arch} {mode}")
            run_probe(instruction, entry, EXCEPTION, source, code, no_address)
            if arch in ("i386", "x86_64", "riscv64"):
                # Only the first part of MOV EAX, imm32 or ADDI a0,a0,7 fits in RAM.
                prefix = bytes.fromhex("1305") if arch == "riscv64" else bytes.fromhex("b87856")
                run_probe(prefix, 0x4000 - len(prefix), FAULT, access_source, 0,
                          virtual if mode == "user" else physical, 0x4000)
            if arch == "x86_64":
                call = bytes.fromhex("ffd0")  # CALL RAX
                stack = 0x2000
                if not (lib.aemu_core_write_ram(core, entry, call, len(call))
                        and lib.aemu_core_write_reg(core, PC, entry)
                        and lib.aemu_core_write_reg(core, 0, entry + len(call))
                        and lib.aemu_core_write_reg(core, 4, stack)
                        and lib.aemu_core_run(core, 1).stop == BUDGET
                        and lib.aemu_core_write_reg(core, 0, 1 << 60)):
                    raise SystemExit(f"cannot initialize x86_64 {mode} indirect CALL probe")
                fault = signal.SIGSEGV if mode == "user" else 13
                run_probe(call, entry, EXCEPTION, source, fault, no_address)
                sp = word()
                if not lib.aemu_core_read_reg(core, 4, ctypes.byref(sp)) or sp.value != stack - 8:
                    raise SystemExit(f"x86_64 {mode} faulting indirect CALL changed RSP")
            if arch in ("loongarch64", "riscv64"):
                run_probe(instruction, entry + 1, FAULT, access_source, 0, virtual, entry + 1)
            if mode == "system" and arch in ("i386", "x86_64"):
                run_probe(bytes.fromhex("e480"), entry, FAULT, access_source, 0, port, 0x80)
            if mode == "system" and arch in ("i386", "x86_64"):
                run_probe(b"\xcc", entry, EXCEPTION, cpu_source, 3, no_address, resume_pc=entry + 1)
            if arch == "aarch64":
                # Linux resets the single breakpoint and watchpoint pairs
                # reported by ID_AA64DFR0_EL1. Higher slots stay undefined.
                for name, msr in (("DBGBVR0", 0xd5100082), ("DBGBCR0", 0xd51000a2),
                                  ("DBGWVR0", 0xd51000c2), ("DBGWCR0", 0xd51000e2)):
                    mrs = msr | (1 << 21)  # Write from x2, then read back into x2.
                    if mode == "user":
                        for op in (msr, mrs):
                            run_probe(struct.pack("<I", op), entry, EXCEPTION, source, code, no_address)
                        continue
                    value = word()
                    if not (lib.aemu_core_write_ram(core, entry, struct.pack("<II", msr, mrs), 8)
                            and lib.aemu_core_write_reg(core, PC, entry)
                            and lib.aemu_core_write_reg(core, 2, 1)
                            and lib.aemu_core_run(core, 2).stop == BUDGET
                            and lib.aemu_core_read_reg(core, 2, ctypes.byref(value))
                            and value.value == 0):
                        raise SystemExit(f"AArch64: incorrect EL1 {name} reset behavior")
                    run_probe(struct.pack("<I", msr | (1 << 8)), entry, EXCEPTION, source, code, no_address)
            if mode == "system" and arch == "aarch64":
                run_probe(struct.pack("<I", 0xd4000001), entry, EXCEPTION, cpu_source,
                          0x56000000, no_address, resume_pc=entry + 4)
            lib.aemu_core_run(core, 0)
            if lib.aemu_core_get_exception(core, ctypes.byref(info)):
                raise SystemExit(f"zero-budget run retained exception metadata for {arch} {mode}")
        finally:
            lib.aemu_core_destroy(core)

    def check_timer(lib, arch):
        mask, expected = {
            "riscv64": (0x60, [0, 0x60, 0x40, 0, 0x20, 0]),
            "aarch64": (7, [3, 7, 5, 1, 5]),
            "loongarch64": (1 << 11, [0, 1 << 11, 0]),
        }[arch]
        prefix, cc = guest_toolchain(arch)
        obj, image = tmp / f"{arch}-timer.o", tmp / f"{arch}-timer.bin"
        run([*cc, "-c", HERE / "core-timer.S", "-o", obj], 0)
        run([prefix + "objcopy", "-O", "binary", "-j", ".text", obj, image], 0)
        code = image.read_bytes()
        count = len(code) // 4
        model = b"max" if arch == "riscv64" else None
        core = lib.aemu_core_create_with_cpu(0x4000, model, None, 0)
        if not core or not lib.aemu_core_write_ram(core, 0, code, len(code)):
            raise SystemExit(f"{arch}: failed to load timer probe")
        try:
            for budget in (count, 1, count):
                if not lib.aemu_core_reset(core):
                    raise SystemExit(f"{arch}: timer reset failed")
                for _ in range(count // budget):
                    result = lib.aemu_core_run(core, budget)
                    if result.stop != BUDGET or result.instructions != budget:
                        raise SystemExit(f"{arch}: timer stopped at {result.pc:#x}")
                observed = []
                for reg in range(10, 10 + len(expected)):
                    value = word()
                    if not lib.aemu_core_read_reg(core, reg, ctypes.byref(value)):
                        raise SystemExit(f"{arch}: cannot read register {reg}")
                    observed.append(value.value & mask)
                if observed != expected:
                    raise SystemExit(f"{arch}: timer states {observed} != {expected}, budget={budget}")
        finally:
            lib.aemu_core_destroy(core)
        print(f"{arch}: CPU timer expiry, reprogramming, single stepping and reset passed")

    for arch in targets:
        program, acc, address, width = programs[arch]
        lib = load_core(arch, "system")
        if arch in ("riscv64", "aarch64", "loongarch64"):
            check_timer(lib, arch)
        check_exception(lib, arch, "system")
        check_decode_replay(lib, arch, "system")
        cores = [lib.aemu_core_create(0x4000) for _ in range(2)]
        try:
            for core, value in zip(cores, (40, 90)):
                if not (core and lib.aemu_core_write_ram(core, 0x100, program, len(program))
                        and lib.aemu_core_write_reg(core, PC, 0x100)
                        and lib.aemu_core_write_reg(core, acc, value)
                        and lib.aemu_core_write_reg(core, address, 0x1000)):
                    raise SystemExit(f"cannot initialize {arch} core")
                result = lib.aemu_core_run(core, 0)
                if (result.stop, result.instructions, result.pc) != (BUDGET, 0, 0x100):
                    raise SystemExit(f"zero budget changed the {arch} core")
                result = lib.aemu_core_run(core, 1)
                if (result.stop, result.instructions) != (BUDGET, 1):
                    raise SystemExit(f"one-step budget failed for {arch}")
            for core, value in zip(cores, (41, 91)):
                result = lib.aemu_core_run(core, 8)
                data, register = ctypes.create_string_buffer(width), word()
                if ((result.stop, result.instructions) != (HALTED, 2)
                        or not lib.aemu_core_read_ram(core, 0x1000, data, width)
                        or int.from_bytes(data.raw, "little") != value
                        or not lib.aemu_core_read_reg(core, acc, ctypes.byref(register))
                        or register.value != value):
                    raise SystemExit(f"halt or instance state mismatch for {arch}")
                if lib.aemu_core_write_ram(core, 0x4000, program, len(program)):
                    raise SystemExit(f"out-of-range RAM write accepted for {arch}")
                lib.aemu_core_write_reg(core, PC, 0x8000)
                result = lib.aemu_core_run(core, 1)
                if result.stop not in (EXCEPTION, FAULT) or result.instructions:
                    raise SystemExit(f"out-of-range fetch did not stop the {arch} core")
            lib.aemu_core_write_reg(cores[0], PC, 0x100)
            if lib.aemu_core_run(cores[0], 1).stop != BUDGET:
                raise SystemExit(f"cannot resume the {arch} core")
            for core, ticks in zip(cores, (4, 3)):
                clock = clock_reads[arch]
                register = word()
                if (not lib.aemu_core_write_ram(core, 0x200, clock, len(clock))
                        or not lib.aemu_core_write_reg(core, PC, 0x200)
                        or lib.aemu_core_run(core, 1).stop != BUDGET
                        or not lib.aemu_core_read_reg(core, acc, ctypes.byref(register))
                        or register.value != ticks):
                    raise SystemExit(f"instruction clock is not isolated for {arch}")
            lib.aemu_core_destroy(cores.pop(1))
            core = cores[0]
            lib.aemu_core_write_reg(core, address, 0x8000)
            lib.aemu_core_write_reg(core, PC, 0x100)
            result = lib.aemu_core_run(core, 2)
            if result.stop not in (EXCEPTION, FAULT) or result.instructions != 1:
                raise SystemExit(f"out-of-range store did not stop the {arch} core")
        finally:
            for core in cores:
                lib.aemu_core_destroy(core)
    print("System core libraries: RAM, register and clock isolation, budgets, halt and fault passed")

    syscalls = {
        "i386": (bytes.fromhex("cd80"), 0, 20, 1, 3),
        "x86_64": (bytes.fromhex("0f05"), 0, 39, 1, 4),
        "aarch64": (struct.pack("<I", 0xd4000001), 8, 172, 4, 4),
        "riscv64": (struct.pack("<I", 0x00000073), 17, 172, 4, 4),
        "loongarch64": (struct.pack("<I", 0x002b0000), 11, 172, 4, 4),
    }
    for arch in targets:
        program, acc, address, width = programs[arch]
        lib = load_core(arch, "user")
        check_exception(lib, arch, "user")
        check_decode_replay(lib, arch, "user")
        syscall, number_reg, number, halt_size, add_size = syscalls[arch]
        code = program[:-halt_size] + syscall + program[:add_size]
        resume_pc = 0x100 + len(code) - add_size
        cores = [lib.aemu_core_create(0x4000) for _ in range(2)]
        try:
            for core, value in zip(cores, (19, 89)):
                if not (core and lib.aemu_core_write_ram(core, 0x100, code, len(code))
                        and lib.aemu_core_write_reg(core, PC, 0x100)
                        and lib.aemu_core_write_reg(core, acc, value)
                        and lib.aemu_core_write_reg(core, address, 0x1000)):
                    raise SystemExit(f"cannot initialize {arch} user core")
                result = lib.aemu_core_run(core, 2)
                if (result.stop, result.instructions) != (BUDGET, 2):
                    raise SystemExit(f"user core budget failed for {arch}")
            for core, value in zip(cores, (20, 90)):
                data = ctypes.create_string_buffer(width)
                if (not lib.aemu_core_read_ram(core, 0x1000, data, width)
                        or int.from_bytes(data.raw, "little") != value):
                    raise SystemExit(f"user RAM state leaked between {arch} cores")
                lib.aemu_core_write_reg(core, number_reg, number)
                budget = 1 if core == cores[0] else (1 << 64) - 1
                result = lib.aemu_core_run(core, budget)
                if (result.stop, result.instructions, result.pc) != (SYSCALL, 1, resume_pc):
                    raise SystemExit(f"user syscall did not yield correctly for {arch}")
                call = Syscall()
                first_arg = {"i386": 0, "x86_64": 0, "aarch64": value,
                             "riscv64": value, "loongarch64": value}[arch]
                if (not lib.aemu_core_get_syscall(core, ctypes.byref(call))
                        or (call.number, call.resume_pc, call.abi, call.args[0])
                        != (number, resume_pc, int(arch == "i386"), first_arg)):
                    raise SystemExit(f"incorrect syscall metadata for {arch}")
                lib.aemu_core_write_reg(core, acc, value + 10)
                result = lib.aemu_core_run(core, 1)
                register = word()
                if (result.stop != BUDGET or result.instructions != 1
                        or not lib.aemu_core_read_reg(core, acc, ctypes.byref(register))
                        or register.value != value + 11):
                    raise SystemExit(f"user core could not resume a syscall for {arch}")
                if lib.aemu_core_get_syscall(core, ctypes.byref(call)):
                    raise SystemExit(f"stale syscall metadata for {arch}")
                lib.aemu_core_write_reg(core, PC, 0x100)
                lib.aemu_core_write_reg(core, address, 0x8000)
                result = lib.aemu_core_run(core, 2)
                info = ExceptionInfo()
                if ((result.stop, result.instructions) != (FAULT, 1)
                        or not lib.aemu_core_get_exception(core, ctypes.byref(info))
                        or info.address != 0x8000):
                    raise SystemExit(f"out-of-range user store did not report the address for {arch}")
            if arch == "x86_64":
                core = cores[0]
                for instruction, abi, arg_reg, expected in (
                        (bytes.fromhex("cd80"), 1, 3, 0xabcdef01),
                        (bytes.fromhex("0f05"), 0, 7, 0x12345678abcdef01)):
                    lib.aemu_core_write_ram(core, 0x200, instruction, len(instruction))
                    lib.aemu_core_write_reg(core, PC, 0x200)
                    lib.aemu_core_write_reg(core, 0, 1)
                    lib.aemu_core_write_reg(core, arg_reg, 0x12345678abcdef01)
                    result = lib.aemu_core_run(core, 1)
                    if (result.stop != SYSCALL
                            or not lib.aemu_core_get_syscall(core, ctypes.byref(call))
                            or (call.number, call.abi, call.args[0], call.resume_pc)
                            != (1, abi, expected, 0x202)):
                        raise SystemExit("x86-64 core could not distinguish native and i386 syscalls")
                    lib.aemu_core_run(core, 0)
                    if lib.aemu_core_get_syscall(core, ctypes.byref(call)):
                        raise SystemExit("zero-budget run did not clear syscall metadata")
        finally:
            for core in cores:
                lib.aemu_core_destroy(core)
    print("User core libraries: instance isolation, syscall and resume passed")
