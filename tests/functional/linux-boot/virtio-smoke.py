#!/usr/bin/env python3
"""Exercise the VirtIO disk, RNG, 9p and networking in one guest."""

from contextlib import ExitStack
import os
import pathlib
import select
import socket
import subprocess
import sys
import tempfile
import time


def receive_request(peer, guest, deadline):
    peer.settimeout(0.2)
    while guest.poll() is None and time.monotonic() < deadline:
        try:
            frame = peer.recv(65536)
        except TimeoutError:
            continue
        if frame[12:14] == b"\x88\xb5" and frame[14:].startswith(b"aemu-virtio-request"):
            return frame
    raise TimeoutError("guest did not send its test frame")


def wait_readable(sock, guest, deadline):
    while guest.poll() is None and time.monotonic() < deadline:
        if select.select([sock], [], [], 0.2)[0]:
            return
    raise TimeoutError("guest did not send its IP request")


def local_address():
    # Connecting a datagram socket selects an interface without sending data.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect(("192.0.2.1", 9))
        address = route.getsockname()[0]
    if address.startswith("127."):
        raise RuntimeError("the userspace network test needs a host IPv4 address")
    return address


def open_listener(stack, address, kind):
    sock = stack.enter_context(socket.socket(socket.AF_INET, kind))
    sock.bind((address, 0))
    if kind == socket.SOCK_STREAM:
        sock.listen(1)
    return sock


def serve_stream(listener, guest, deadline, request, reply):
    wait_readable(listener, guest, deadline)
    peer, _ = listener.accept()
    with peer:
        peer.settimeout(max(0.001, deadline - time.monotonic()))
        data = b""
        while len(data) < len(request):
            part = peer.recv(len(request) - len(data))
            if not part:
                break
            data += part
        if data != request:
            raise OSError(f"unexpected stream request {data!r}")
        peer.sendall(reply)


def serve_ip(guest, deadline, udp, tcp, http):
    wait_readable(udp, guest, deadline)
    packet, address = udp.recvfrom(64)
    if packet != b"virtio udp request":
        raise OSError(f"unexpected datagram {packet!r}")
    udp.sendto(b"virtio udp reply", address)
    serve_stream(tcp, guest, deadline, b"virtio tcp request", b"virtio tcp reply")
    body = b"virtio http reply\n"
    response = f"HTTP/1.0 200 OK\r\nContent-Length: {len(body)}\r\nConnection: close\r\n\r\n".encode()
    serve_stream(http, guest, deadline, b"GET /health HTTP/1.0\r\n\r\n", response + body)


def device(kind, options=""):
    bus = "pci" if os.getenv("VIRTIO_PCI_TEST") == "1" else "mmio"
    suffix = "," + options if options else ""
    return ["-device", f"virtio-{kind}-{bus}{suffix}"]


def check_multiple_devices(log, seconds, console, command):
    with tempfile.TemporaryDirectory() as scratch:
        root = pathlib.Path(scratch)
        first, second = root / "first, readonly.raw", root / "second.raw"
        first_data = b"first raw disk".ljust(4096, b"\0")
        first.write_bytes(first_data)
        second.write_bytes(b"second raw disk".ljust(8192, b"\0"))
        source, output = root / "src", root / "out, sharing"
        source.mkdir()
        output.mkdir()
        source_message = source / "message"
        source_message.write_bytes(b"first exported directory\n")
        (output / "message").write_bytes(b"second exported directory\n")
        args = [*command, *device("blk", f"file={escape_path(first)},readonly=on"),
                *device("blk", f"readonly=off,file={escape_path(second)}"),
                *device("9p", f"path={escape_path(source)},mount_tag=src"),
                *device("9p", f"mount_tag=out,readonly=off,path={escape_path(output)}"),
                "-append", f"console={console} -- aemu-multi"]
        with open(log, "wb") as transcript:
            result = subprocess.run(args, stdin=subprocess.DEVNULL, stdout=transcript,
                                    stderr=subprocess.STDOUT, timeout=seconds)
        data = pathlib.Path(log).read_bytes()
        if result.returncode or b"AEMU_VIRTIO_MULTI_OK" not in data.splitlines() or b"reboot: Power down" not in data:
            raise SystemExit(f"VirtIO multi-device guest failed. See {log}")
        if first.read_bytes() != first_data or not second.read_bytes().startswith(b"second disk written\n"):
            raise SystemExit(f"VirtIO disk writes reached the wrong backend. See {log}")
        if (source_message.read_bytes() != b"first exported directory\n" or
            (output / "result").read_bytes() != b"second export written\n"):
            raise SystemExit(f"VirtIO 9p writes reached the wrong export. See {log}")
    print(f"Two VirtIO disks and two tagged 9p shares passed. See {log}")


def escape_path(path):
    return str(path).replace(",", ",,")


def main():
    log, seconds, console, *command = sys.argv[1:]
    if os.getenv("VIRTIO_MULTI") == "1":
        check_multiple_devices(log, float(seconds), console, command)
        return
    deadline = time.monotonic() + float(seconds)
    writable = os.getenv("VIRTIO_9P_RW") == "1"
    user_net = os.getenv("VIRTIO_NET_TEST") == "user"
    with tempfile.TemporaryDirectory() as scratch, ExitStack() as stack:
        root = pathlib.Path(scratch)
        share = root / "share"
        (share / "sub").mkdir(parents=True)
        (share / "sub" / "message").write_text("virtio shared file\n")
        (share / "link").symlink_to("sub/message")
        (root / "outside").write_text("outside the export\n")
        (share / "outside-link").symlink_to("../outside")
        disk = root / "disk.raw"
        disk.write_bytes(b"virtio disk fixture".ljust(4096, b"\0"))
        args = ["aemu-share-rw"] if writable else []
        share_options = f"path={escape_path(share)},mount_tag=host"
        if writable:
            share_options += ",readonly=off"
        command += device("blk", f"file={escape_path(disk)},readonly=on")
        command += device("rng")
        command += device("9p", share_options)
        if user_net:
            host = local_address()
            udp = open_listener(stack, host, socket.SOCK_DGRAM)
            tcp = open_listener(stack, host, socket.SOCK_STREAM)
            http = open_listener(stack, host, socket.SOCK_STREAM)
            args += ["aemu-net-user", host, *(str(s.getsockname()[1]) for s in (udp, tcp, http))]
            backend = None
            pass_fds = ()
            command += device("net", "backend=user")
        else:
            peer, backend = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
            stack.enter_context(peer)
            stack.enter_context(backend)
            pass_fds = (backend.fileno(),)
            command += device("net", f"fd={backend.fileno()}")
        cmdline = f"console={console}"
        if args:
            cmdline += " -- " + " ".join(args)
        command += ["-append", cmdline]
        with open(log, "wb") as transcript, subprocess.Popen(
                command, stdin=subprocess.DEVNULL, stdout=transcript,
                stderr=subprocess.STDOUT, pass_fds=pass_fds) as guest:
            if backend is not None:
                backend.close()
            try:
                if user_net:
                    serve_ip(guest, deadline, udp, tcp, http)
                else:
                    request = receive_request(peer, guest, deadline)
                    # Let the guest reach its blocking receive before injecting the reply.
                    time.sleep(0.05)
                    peer.send(request[6:12] + b"\x02\x00\x00\x00\x00\x01\x88\xb5" +
                              b"aemu-virtio-reply")
                status = guest.wait(timeout=max(0, deadline - time.monotonic()))
            except (TimeoutError, subprocess.TimeoutExpired, OSError) as error:
                guest.kill()
                guest.wait()
                raise SystemExit(f"{error}. See {log}") from error
        data = pathlib.Path(log).read_bytes()
        if status or b"AEMU_VIRTIO_OK" not in data.splitlines() or b"reboot: Power down" not in data:
            raise SystemExit(f"VirtIO guest failed with exit status {status}. See {log}")
        if writable and ((share / "result").read_bytes() != b"virtio guest wrote\n" or
                         (share / "staging").exists() or (share / "moved").exists()):
            raise SystemExit(f"9p writes did not persist as expected. See {log}")
        if not writable and ((share / "sub" / "message").read_bytes() != b"virtio shared file\n" or
                             (share / "forbidden").exists()):
            raise SystemExit(f"read-only 9p export changed. See {log}")
    share_mode = "read-write" if writable else "read-only"
    network = "UDP, TCP and HTTP" if user_net else "packet socket"
    print(f"VirtIO disk, entropy, {share_mode} 9p and {network} passed. See {log}")


if __name__ == "__main__":
    main()
