#!/usr/bin/env python3
"""Exercise GB100 diagnostics and plan validation without the NVIDIA SDK."""
from hashlib import sha256
from io import BytesIO
from importlib.util import find_spec
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent


def run(tool, *args, error=None):
    command = [sys.executable, HERE / tool, *args]
    result = subprocess.run(command, capture_output=True, text=True, timeout=60)
    if error is None:
        if result.returncode:
            raise RuntimeError(result.stderr)
    elif not result.returncode or error not in result.stderr:
        raise AssertionError(f"Expected {error!r}, got {result.stderr!r}")


def profiles(work):
    trace = work / "trace"
    baseline = work / "profile.json"

    def write(entry, ns, loads=1):
        trace.write_text(f"gb100 profile entry={entry:#x} crc=aabbaabb host_ns={ns} "
                         f"issued=2 split=0 loads={loads} LDG=1 EXIT=1\n")

    write(4096, 100)
    run("profile.py", trace, "--save", baseline)
    write(8192, 109)
    run("profile.py", trace, "--baseline", baseline, "--max-slowdown", "10")
    run("profile.py", trace, "--baseline", baseline, "--max-slowdown", "5", error="slowdown")
    write(8192, 100, loads=2)
    run("profile.py", trace, "--baseline", baseline, error="workload differs")


def failures(work):
    trace = work / "failure"
    output = work / "cases"
    # Two clients reuse one handle and fail out of order. Only BAD_INSN belongs to this set.
    word = "002fe200080008002000000603037c32"
    trace.write_text(
        "gb100 QMD=41 launch pc=0x1000 channel=0x3 client=0x1\n"
        "gb100 QMD=41 launch pc=0x7000 channel=0x3 client=0x2\n"
        f"gb100 compute failure channel=0x3 client=0x1 pc=0x1100 insn={word} warp=2 cta=1,0,0\n"
        "gb100 compute failure channel=0x3 client=0x2 pc=0x7000 insn=00000000000000000000000000000000 "
        "warp=0 cta=0,0,0\n"
        "gb100 grid error=7 channel=0x3 client=0x2\n"
        "gb100 grid error=3 channel=0x3 client=0x1\n"
        f"code=3 pc=0x40 warp=0 instruction={word} kernel=test\n")
    run("scan.py", "--extract", output, "--log", trace, "--check")
    cases = json.loads((output / "cases.json").read_text())
    assert list(cases) == [word] and len(cases[word]) == 2
    assert "offset=0x100" in cases[word][0] and "offset=0x40" in cases[word][1]
    assert (output / f"{word}.bin").read_bytes() == bytes.fromhex(word)[::-1]


def device_logs(work):
    serial = work / "serial.log"
    events = work / "gb100.log"
    tool = "nvidia/check-device.py"
    serial.write_text("UVM allocation=4194304 total=536870912 free=400000000 base=0x400000\n")
    notification = ("gb100 interrupt vector=65 msi=0 msix=1\n"
                    "gb100 access counter=0 base=0x400000 addr=0x410000 count=2 mask=0x2 put=1\n")
    events.write_text(notification)
    run(tool, work, "managed", "counters", error="did not drain")
    drained = notification + "gb100 access drained buffer=0 get=1\n"
    events.write_text(drained)
    run(tool, work, "managed", "counters")
    events.write_text(drained.replace("addr=0x410000", "addr=0x400000"))
    run(tool, work, "managed", "counters", error="Unexpected access counter")
    events.write_text(drained + "gb100 page fault channel=1 addr=0x410000\n")
    run(tool, work, "managed", "counters", error="fault could explain")
    event = ("gb100 GSP driver=test-build\n"
             "gb100 fault channel=0x3 client=0x1 xid=31\n"
             "gb100 reply fn=0x1003 seq=0 result=0\n"
             "gb100 interrupt vector=0 msi=0 msix=1\n"
             "gb100 event published client=0x2 xid=31 put=1 bytes=64\n")
    events.write_text(event + "gb100 event drained client=0x2 get=1 bytes=64\n")
    run(tool, work, "vmGraph")
    events.write_text(event + "gb100 event drained client=0x1 get=1 bytes=64\n")
    run(tool, work, "vmGraph", error="did not consume")


def prefill_checks():
    # Keep NumPy optional for builds without the model checks. These
    # reference vectors do not require gguf-py, a model or a GPU.
    import numpy as np
    sys.path.insert(0, str(HERE / "nvidia"))
    import prefill as ref

    # A peak can exceed its bound even with a small relative L2.
    expected = np.ones((128, 128), "f4")
    actual = expected.copy()
    actual[2, 17] += 0.0001
    assert ref.relative(actual, expected) < 1.e-5
    with np.testing.assert_raises_regex(ValueError, r"largest error at \(2, 17\)"):
        ref.validate("projection", actual, expected, 1.e-5)
    # Distributed error can fail the L2 bound before the peak bound.
    with np.testing.assert_raises_regex(ValueError, "exceeds tolerance"):
        ref.validate("projection", expected * 1.00002, expected, 1.e-5)

    # Hardware replay compares bits and reports the original output row.
    actual[1, 43], expected[1, 43] = -0., 0.
    with np.testing.assert_raises_regex(ValueError, r"first mismatch at \(1, 171\)"):
        ref.identical("MMQ", actual, expected, start=128)

    tokens = np.arange(285, dtype="<i4")
    start = b"AEMU prefill 3\ntokens 285\n"
    np.testing.assert_array_equal(ref.prompt(BytesIO(start + tokens.tobytes())), tokens)
    with np.testing.assert_raises_regex(ValueError, "truncated prompt"):
        ref.prompt(BytesIO(start + tokens[:-1].tobytes()))
    decode = BytesIO(b"tokens 1\n" + tokens[3:4].tobytes() + b"end\n")
    assert not list(ref.records(decode))
    np.testing.assert_array_equal(ref.prompt(decode, first=False), [3])
    assert ref.prompt(decode, first=False) is None
    with np.testing.assert_raises_regex(ValueError, "after end"):
        ref.prompt(BytesIO(b"end\ntrailing"), first=False)
    with np.testing.assert_raises_regex(ValueError, "prompt length"):
        ref.prompt(BytesIO(b"AEMU prefill 3\ntokens 1025\n"))
    # The second query sets a new maximum and rescales its FP16 accumulator.
    scores = np.array([[[0, -np.inf], [0, np.log(2)]]], "f4")
    values = np.array([[[2, 4], [5, -2]]], "f4")
    np.testing.assert_allclose(ref.half_attention(scores, values), [[[2, 4], [4, 0]]])
    for size in (1, 9):
        x = np.zeros((size, 32), "f4")
        x[:, :2] = (127, 0.25)
        # The CPU's Q5_1 offset uses the quantized sum. CUDA keeps the
        # sum of the unquantized inputs even when the dot products agree.
        cpu, dcpu, scpu = ref.q5_activations(x, False)
        gpu, dgpu, sgpu = ref.q5_activations(x, True)
        np.testing.assert_array_equal(cpu, gpu)
        np.testing.assert_array_equal(dcpu, dgpu)
        np.testing.assert_array_equal(sgpu - scpu, 0.25)
        block = np.zeros((1, 24), np.uint8)
        block[0, :4] = np.array([0.5, -1], "<f2").view("u1")
        block[0, 4] = 1
        block[0, 8] = 3
        a, b = ref.q5_products(block, [{"input": x}] * 2)
        np.testing.assert_array_equal(a, 127 * (19 / 2 - 1))
        np.testing.assert_array_equal(b, a - 0.25)
        # The single-token kernel rounds the product of the two half
        # scales before multiplying by the integer dot product.
        a = np.zeros_like(x)
        a[:, 0] = 1
        block[0, :4] = np.array([0.3, 0], "<f2").view("u1")
        cpu_out, gpu_out = ref.q5_products(block, [{"input": a}] * 2)
        scale = np.float32(np.float16(0.3)) * np.float32(np.float16(1 / 127))
        rounded = np.float32(np.float16(scale))
        assert rounded != scale
        np.testing.assert_array_equal(cpu_out, scale * (19 * 127))
        np.testing.assert_array_equal(gpu_out, (rounded if size == 1 else scale) * (19 * 127))
    # The Q4_0 vector kernel corrects the unsigned dot product using
    # the original query. With a block scale of 1/2 this changes 127 to 126.
    q = x[:1, None, :]
    keys = np.ones_like(q)
    key = np.zeros((1, 1, 1, 18), "u1")
    key[..., :2] = np.array([0.5], "<f2").view("u1")
    key[..., 2:] = 0xaa
    np.testing.assert_array_equal(ref.vector_scores(q, keys, key.view("V18").reshape(1, 1, 1)), 126)
    np.testing.assert_array_equal(ref.vector_scores(q, keys, np.empty((1, 1, 1), "V34")), 127)
    for cuda in (False, True):
        theta = ref.angles(np.array([0, 1], "f4"), 4, 10000, cuda)
        np.testing.assert_allclose(theta, [[0, 0], [1, 0.01]], rtol=1.e-6)
        unit = np.array([[[1, 2, 3, 4]]], "f4")
        angle = np.array([[np.pi / 2, 0]], "f4")
        np.testing.assert_allclose(ref.rotate(unit, angle), [[[-3, 2, 1, 4]]], atol=1.e-6)
        np.testing.assert_allclose(ref.rotate(unit, angle, True), [[[-2, 1, 3, 4]]], atol=1.e-6)
    header = b"query f32 2 1 1 1 4 8 8 8 8\n"
    with np.testing.assert_raises_regex(ValueError, "truncated"):
        ref.tensor(BytesIO(header + bytes(4)), "query")
    x = np.zeros((1, 256), dtype="<f4")
    np.testing.assert_array_equal(ref.q8_values(x, False), x)
    np.testing.assert_array_equal(ref.q8_values(x, True), x)
    x[0, [0, 32]] = [127, 0.25]
    assert ref.q8_values(x, False)[0, 32] == 0  # Q8_K shares one scale.
    np.testing.assert_allclose(ref.q8_values(x, True)[0, 32], 0.25, rtol=0.001)
    rows = np.zeros((1, 32), dtype="<f4")
    rows[0, [0, 1, 16]] = [-8, 7, 4]
    block = bytes([0, 0x3c, 0xc0, 0x8f] + [0x88] * 14)
    key = np.frombuffer(block, "V18").reshape(1, 1, 1)
    for cuda in (False, True):
        fp16 = rows[None].astype("<f2")
        decoded, _ = ref.kv(None, fp16, rows, np.array([0]), cuda)
        np.testing.assert_array_equal(decoded[0], rows)
        decoded, saved = ref.kv(None, key, rows, np.array([0]), cuda)
        np.testing.assert_array_equal(decoded[0], rows)
        damaged = np.zeros((1, 2, 1), "V18")
        with np.testing.assert_raises_regex(ValueError, "previous KV"):
            ref.kv(saved, damaged, rows, np.array([1]), cuda)
        with np.testing.assert_raises_regex(ValueError, r"KV encoding .*first mismatch at \(0, 1\)"):
            ref.kv(None, damaged, rows, np.array([0]), cuda)
        data = dict(rows=[(rows, np.array([0]))] * 2, query=rows[None, :],
                    backend="cuda" if cuda else "cpu",
                    key=key, value=key, scale=np.float32(1 / np.sqrt(32)),
                    mask=np.zeros((1, 1, 1), "<f2"))
        np.testing.assert_array_equal(ref.attention(data, {}, cuda), rows[None, :])
        data["mask"][0, 0, 0] = -np.inf
        with np.testing.assert_raises_regex(ValueError, "causal mask"):
            ref.attention(data, {}, cuda)


def plan_cache(work):
    # /bin/false marks the point where a valid entry would start the guest.
    image = work / "initrd"
    image.write_bytes(b"test image")
    digest = sha256(image.read_bytes()).hexdigest()
    gpu = "gb100-pci,vram=2G"
    key = sha256(f"trtFp8\n{digest}\n-device\n{gpu}\n".encode()).hexdigest()
    entry = work / f"trtFp8-{key}"
    metadata = entry / "metadata"
    plan = entry / "model.plan"
    sums = entry / "SHA256SUMS"

    def check(message):
        command = [HERE / "nvidia/run.sh", "/bin/false", "unused", image, work / "out", "trtFp8"]
        env = dict(os.environ, TRT_CACHE_DIR=str(work), GB100_VRAM="2G")
        result = subprocess.run(command, env=env, capture_output=True, text=True, timeout=10)
        assert result.returncode and message in result.stderr, result.stderr

    check("Emulator exited")
    assert not entry.exists() and not list(work.glob(".build.*"))
    entry.mkdir()
    plan.write_bytes(b"test plan")
    metadata.write_text(f"sample=trtFp8\ninitrd_sha256={digest}\nGPU={gpu}\n")
    hashes = subprocess.check_output(["sha256sum", plan.name, metadata.name], cwd=entry)
    sums.write_bytes(hashes)
    check("Emulator exited")
    sums.write_bytes(hashes.splitlines(keepends=True)[1])
    check("Invalid TensorRT cache entry")
    sums.write_bytes(hashes)
    plan.write_bytes(b"changed")
    check("Invalid TensorRT cache entry")
    metadata.write_text(metadata.read_text().replace("2G", "3G"))
    sums.write_bytes(subprocess.check_output(["sha256sum", plan.name, metadata.name], cwd=entry))
    check("Invalid TensorRT cache entry")


if __name__ == "__main__":
    with TemporaryDirectory() as path:
        profiles(Path(path))
        failures(Path(path))
        plan_cache(Path(path))
        device_logs(Path(path))
    if find_spec("numpy"):
        prefill_checks()
        print("Quantized projection, KV packing and attention reference checks passed")
    print("GB100 profiles, SASS extraction, plan and device trace checks passed")
