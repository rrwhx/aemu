"""Small CUDA Driver API binding shared by the ISA and llama.cpp probes."""
from contextlib import contextmanager
import ctypes as ct
from os import fsencode
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from b200.cubin import kernel_text

U64 = ct.c_uint64
U32 = ct.c_uint32
Handle = ct.c_void_p
MAX_DYNAMIC_SHARED_SIZE_BYTES = 8  # CU_FUNC_ATTRIBUTE_MAX_DYNAMIC_SHARED_SIZE_BYTES


def kernel_index(directory):
    """Match b6500 symbols independently of cuobjdump's file numbers."""
    entries = [(name, path) for path in directory.glob("*.cubin")
               for name, _ in kernel_text(path)]

    def resolve(pattern):
        matches = [path for name, path in entries if pattern in name]
        if len(matches) != 1:
            raise ValueError(f"expected one kernel matching {pattern}, found {len(matches)}")
        return matches[0]

    return resolve


class Device:
    def __init__(self, library):
        self.lib = ct.CDLL(str(library.resolve() if isinstance(library, Path) else library))
        self.diagnostic = getattr(self.lib, "aemu_cuda_diagnostic", None)
        if self.diagnostic:
            self.diagnostic.restype = ct.c_char_p
        self.ctx = Handle()
        device = ct.c_int()
        self.call("cuInit", 0)
        self.call("cuDeviceGet", ct.byref(device), 0)
        name = ct.create_string_buffer(256)
        self.call("cuDeviceGetName", name, len(name), device)
        self.name = name.value.decode()
        self.call("cuCtxCreate_v2", ct.byref(self.ctx), 0, device)

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.call("cuCtxDestroy_v2", self.ctx)

    def call(self, name, *args):
        status = getattr(self.lib, name)(*args)
        if status:
            detail = self.diagnostic() if self.diagnostic else None
            message = f"{name} returned CUDA error {status}"
            raise RuntimeError(message + (f" ({detail!r})" if detail else ""))

    def memory(self, size, data=None):
        addr = U64()
        self.call("cuMemAlloc_v2", ct.byref(addr), ct.c_size_t(size))
        if data is not None:
            assert len(data) == size
            self.write(addr.value, data)
        return addr.value

    def write(self, address, data):
        self.call("cuMemcpyHtoD_v2", U64(address), data, ct.c_size_t(len(data)))

    def read(self, address, size):
        buffer = ct.create_string_buffer(size)
        self.call("cuMemcpyDtoH_v2", buffer, U64(address), ct.c_size_t(size))
        return buffer.raw

    def module(self, path):
        mod = Handle()
        self.call("cuModuleLoad", ct.byref(mod), fsencode(path))
        entries = {name for name, _ in kernel_text(path)}

        def lookup(pattern):
            symbol = pattern
            if pattern not in entries:
                symbol, = [name for name in entries if pattern in name]
            fn = Handle()
            self.call("cuModuleGetFunction", ct.byref(fn), mod, symbol.encode())
            max_shared = 48 * 1024

            def launch(*args, grid=1, grid_y=1, block=32, warps=1, shared=0):
                nonlocal max_shared
                if shared > max_shared:
                    self.call("cuFuncSetAttribute", fn, MAX_DYNAMIC_SHARED_SIZE_BYTES, shared)
                    max_shared = shared
                values = [U64(x) if isinstance(x, int) else x for x in args]
                params = (Handle * len(values))(*[ct.addressof(v) for v in values])
                self.call("cuLaunchKernel", fn, grid, grid_y, 1, block, warps, 1,
                          shared, None, params, None)

            return launch

        return lookup


@contextmanager
def driver_runner(path, image, capacity):
    with Device(path) as gpu:
        print(f"CUDA driver {path}, device {gpu.name}")
        lookup = gpu.module(image)
        src, dst = gpu.memory(capacity), gpu.memory(capacity)

        def run(entry, lanes, data, size):
            gpu.write(src, data)
            gpu.call("cuMemsetD8_v2", U64(dst), 0, ct.c_size_t(size))
            lookup(entry)(src, dst, block=lanes)
            return gpu.read(dst, size)

        yield run
