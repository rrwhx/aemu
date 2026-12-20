"""Read kernel text from the little-endian ELF64 CUBINs used by the tests."""
import struct


def kernel_text(cubin):
    image = cubin.read_bytes()
    ident, _, machine, _, _, _, shoff, _, _, _, _, stride, count, strings = struct.unpack_from(
        "<16sHHIQQQIHHHHHH", image)
    if ident[:6] != b"\x7fELF\x02\x01" or machine != 190 or stride != 64 or strings >= count:
        raise ValueError(f"{cubin} is not a supported CUDA ELF64 image")
    sections = [struct.unpack_from("<IIQQQQIIQQ", image, shoff + stride * i)
                for i in range(count)]
    names = sections[strings][4]
    for section in sections:
        name = names + section[0]
        if image.startswith(b".text.", name):
            symbol = image[name+6:image.index(b"\0", name)].decode()
            start, size = section[4:6]
            yield symbol, image[start:start+size]
