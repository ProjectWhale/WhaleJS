"""Pack the native runtime and its image-relative symbol map into the AOT SDK."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys


def generate(runtime):
    runner = shlex.split(os.getenv("WHALE_TEMPLATE_RUNNER", ""))
    layout, *symbols = subprocess.check_output(
        [*runner, runtime.resolve(), "--describe"], text=True, timeout=60
    ).splitlines()
    rx, rw, code_size, data_size, header = map(int, layout.split())
    image = runtime.read_bytes()

    def slot(tag, size):
        pattern = tag + bytes(size - len(tag))
        start = image.index(pattern)
        if image.find(pattern, start + 1) != -1:
            raise ValueError(f"ambiguous runtime slot {tag!r}")
        return start

    code = slot(b"WhaleJS-AOT:RX", code_size)
    data = slot(b"WhaleJS-AOT:RW", data_size)
    if data % 16 or header + code_size != data_size or not symbols:
        raise ValueError("invalid template layout")
    yield "/* Generated from the matching runtime build. */"
    yield f"#define WHALE_IMAGE_SIZE {len(image)}"
    yield f"#define WHALE_TEXT_OFFSET {code}"
    yield f"#define WHALE_DATA_OFFSET {data}"
    yield f"#define WHALE_TEXT_ADDRESS {rx}ULL"
    yield f"#define WHALE_DATA_ADDRESS {rw}ULL"
    yield f'_Static_assert(sizeof(WhaleLinkData) == {data_size}, "incompatible runtime");'
    yield "static const WhaleLinkSymbol symbols[] = {"
    for row in symbols:
        name, value = row.split()
        if not re.fullmatch(r"[a-zA-Z_]\w*", name) or not 0 < int(value) < 2**32:
            raise ValueError(f"invalid runtime symbol {row}")
        yield f'    {{"{name}", {value}ULL}},'
    yield "    {NULL, 0}"
    yield "};"
    # Leave the two large zero-filled slots out of the archive. Retain the
    # markers and all executable headers, sections and platform relocations.
    yield "static void copy_runtime(unsigned char *image) {"
    start = 0
    for stop, size in sorted([(code, code_size), (data, data_size), (len(image), 0)]):
        end = stop + (16 if size else 0)
        if end > start:
            yield f"    memcpy(image + {start},"
            for i in range(start, end, 128):
                chunk = image[i:min(i + 128, end)]
                yield '        "' + "".join(f"\\x{v:02x}" for v in chunk) + '"'
            yield f"        , {end - start});"
        start = stop + size
    yield "}"


if __name__ == "__main__":
    runtime, output = map(Path, sys.argv[1:])
    contents = ("\n".join(generate(runtime)) + "\n").encode("ascii")
    output.parent.mkdir(parents=True, exist_ok=True)
    if not output.exists() or output.read_bytes() != contents:
        output.write_bytes(contents)
