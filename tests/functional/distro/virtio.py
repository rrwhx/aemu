#!/usr/bin/env python3
"""Run real console and vsock drivers, optionally with user networking."""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import selectors
import shutil
import socket
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / "tests"))
from guest_toolchain import ARCHITECTURES, guest_toolchain


def initrd(args, out):
    _, cc = guest_toolchain(args.arch, fixture=True)
    subprocess.run([*cc, "-static", "-O2", HERE / "virtio-guest.c", "-o", out / "init"], check=True)
    (out / "dev").mkdir()
    entries = ["dev", "init"]
    if args.module:
        shutil.copyfile(args.module, out / "module.ko")
        entries.append("module.ko")
    archive = out / "test.cpio"
    with archive.open("wb") as stream:
        subprocess.run(["cpio", "--quiet", "-o", "-H", "newc"], input="\n".join(entries) + "\n",
                       text=True, stdout=stream, cwd=out, check=True)
    return archive


def local_port(kind):
    with socket.socket(type=kind) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def boot(args, out, archive, bus, stack):
    selector = stack.enter_context(selectors.DefaultSelector())
    console, guest = [stack.enter_context(s) for s in socket.socketpair()]
    selector.register(console, selectors.EVENT_READ)
    listener = stack.enter_context(socket.socket(socket.AF_UNIX))
    path = out / (bus + ".sock")
    listener.bind(str(path))
    listener.listen(1)
    selector.register(listener, selectors.EVENT_READ)
    cmd = [args.build_dir / f"aemu-system-{args.arch}", "-m", "320M",
           "-kernel", args.kernel, "-initrd", archive, "-icount", "shift=2,sleep=off",
           "-device", f"virtio-console-{bus},fd={guest.fileno()}",
           "-device", f"virtio-vsock-{bus},port=1234,path={str(path).replace(',', ',,')}"]
    if args.arch == "riscv64":
        cmd += ["-bios", args.bios]
    if args.arch == "x86_64":
        cmd += ["-cpu", "x86-64-v3"]
    if args.net:
        tcp = local_port(socket.SOCK_STREAM)
        udp = local_port(socket.SOCK_DGRAM)
        cmd += ["-device", f"virtio-net-{bus},backend=user,hostloopback=on,hostfwd=tcp::{tcp}-:12345,"
                f"hostfwd=udp:127.0.0.1:{udp}-10.0.2.15:12345"]
    tty = "ttyAMA0" if args.arch == "aarch64" else "ttyS0"
    cmd += ["-append", f"console={tty}" + (" -- network" if args.net else "")]
    log = bytearray()
    connections = 0
    pending = bytearray()
    client = datagram = None
    pong = False
    start = time.monotonic()
    with subprocess.Popen(cmd, pass_fds=(guest.fileno(),), stdin=subprocess.PIPE, bufsize=0,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as p:
        guest.close()
        selector.register(p.stdout, selectors.EVENT_READ)
        try:
            while p.poll() is None:
                if time.monotonic() - start > args.timeout:
                    raise TimeoutError(f"{bus} guest timeout")
                for key, _ in selector.select(1):
                    sock = key.fileobj
                    if sock is listener:
                        stream, _ = listener.accept()
                        connections += 1
                        selector.register(stack.enter_context(stream), selectors.EVENT_READ)
                        continue
                    data = os.read(sock.fileno(), 65536)
                    if not data:
                        selector.unregister(sock)
                    elif sock is p.stdout:
                        log += data
                        if args.net and not client and b"AEMU_TCP_READY" in log:
                            client = stack.enter_context(socket.create_connection(("127.0.0.1", tcp)))
                            selector.register(client, selectors.EVENT_READ)
                        if args.net and not datagram and b"AEMU_UDP_READY" in log:
                            datagram = stack.enter_context(socket.socket(type=socket.SOCK_DGRAM))
                            selector.register(datagram, selectors.EVENT_READ)
                            datagram.sendto(b"ping", ("127.0.0.1", udp))
                    elif sock is datagram:
                        pong = data == b"pong"
                    elif sock is console:
                        pending += data
                        if pending == b"console":
                            sock.sendall(pending)
                            pending.clear()
                    else:
                        sock.sendall(data)
        finally:
            if p.poll() is None:
                p.kill()
            log += p.stdout.read()
            (out / (bus + ".log")).write_bytes(log)
    if p.returncode or (args.net and not pong):
        raise RuntimeError(f"{bus} exit={p.returncode} UDP reply={pong}")
    if connections != 2:
        raise RuntimeError(f"{bus} expected two vsock connections, got {connections}")
    expected = [b"AEMU_HVC_OK", b"AEMU_VSOCK_OK", b"AEMU_INIT_OK", b"reboot: Power down"]
    if args.module:
        expected.append(b"AEMU_MODULE_OK")
    if args.net:
        expected.append(b"AEMU_FORWARD_OK")
    for marker in expected:
        if marker not in log:
            raise RuntimeError(f"{bus}: missing {marker!r}")
    print(f"{args.arch} {bus}: Linux VirtIO guest checks passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arch", choices=ARCHITECTURES)
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build")
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--module", type=Path, help="also insert this uncompressed module with no dependencies")
    parser.add_argument("--bios", default="/usr/lib/riscv64-linux-gnu/opensbi/generic/fw_dynamic.bin")
    parser.add_argument("--net", action="store_true", help="check TCP and UDP forwarding with libslirp")
    parser.add_argument("--bus", choices=("mmio", "pci"), action="append")
    parser.add_argument("--timeout", type=int, default=360)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if args.output:
        out = args.output.resolve()
        out.mkdir(parents=True)
    else:
        out = Path(tempfile.mkdtemp(prefix="virtio-", dir=args.build_dir.resolve()))
    print(f"Logs in {out}", flush=True)
    archive = initrd(args, out)
    for bus in args.bus or ("mmio", "pci"):
        with ExitStack() as stack:
            boot(args, out, archive, bus, stack)


if __name__ == "__main__":
    main()
