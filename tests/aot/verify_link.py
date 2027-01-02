"""Check the private host linker without any tools on PATH or runtime files."""

import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

suffix = ".exe" if os.name == "nt" else ""
tool = Path(sys.argv[1]).resolve() / ("whale-link" + suffix)
runner = sys.argv[2:]  # Optional absolute path to qemu-aarch64 and its arguments.
env = {**os.environ, "PATH": ""}


def run(*args, status=0):
    result = subprocess.run([*runner, *args], cwd=run_dir, env=env,
                            capture_output=True, timeout=60)
    assert result.returncode == status, (args, result.returncode, result.stderr)
    return result.stderr


def check_sections(template, program):
    # An array named ".text" may still be classified as data by LLVM-MinGW.
    # Verify both actual OS mappings and that the code was linked on disk.
    code = template.index(b"WhaleJS-AOT:RX" + bytes(128))
    data = template.index(b"WhaleJS-AOT:RW" + bytes(128))
    assert program[code:code + 16] != template[code:code + 16]
    if template[:2] == b"MZ":
        pe, = struct.unpack_from("<I", template, 60)
        count, = struct.unpack_from("<H", template, pe + 6)
        optional, = struct.unpack_from("<H", template, pe + 20)
        sections = {}
        for i in range(count):
            pos = pe + 24 + optional + 40 * i
            size, start = struct.unpack_from("<II", template, pos + 16)
            flags, = struct.unpack_from("<I", template, pos + 36)
            sections[range(start, start + size)] = flags >> 29
        assert next(v for r, v in sections.items() if code in r) == 3  # RX
        assert next(v for r, v in sections.items() if data in r) == 6  # RW
    else:
        assert template[:6] == b"\x7fELF\x02\x01"
        ph, = struct.unpack_from("<Q", template, 32)
        step, count = struct.unpack_from("<HH", template, 54)
        loads = {}
        for i in range(count):
            pos = ph + step * i
            kind, flags, start = struct.unpack_from("<IIQ", template, pos)
            size, = struct.unpack_from("<Q", template, pos + 32)
            if kind == 1:
                loads[range(start, start + size)] = flags
        assert next(v for r, v in loads.items() if code in r) == 5  # RX
        assert next(v for r, v in loads.items() if data in r) == 6  # RW


Path("temp").mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(dir="temp", prefix="link test ") as tmp:
    directory = Path(tmp).resolve()
    run_dir = directory / "empty"
    run_dir.mkdir()
    linker = directory / tool.name
    shutil.copy2(tool, linker)
    source = directory / "program input.c"
    output = directory / ("output" + suffix)
    source.write_text("""
        #ifndef WHALE_AOT_NO_MAIN
        #error missing library mode
        #endif
        static int scale(int n) { return n * 3; }
        static int (*const call)(int) = scale;
        static const char *names[] = {"zero", "one"};
        static int value;
        int whale_program(int argc, char **argv) {
            volatile unsigned char frame[12345];
            value = argc;
            frame[12344] = (unsigned char)call(value);
            return frame[12344] + (argv[1][0] == names[1][1]);
        }
    """, encoding="ascii")
    run(linker, source, output)
    template = tool.with_name("whale-aot-runtime" + suffix)
    check_sections(template.read_bytes(), output.read_bytes())
    app = output.rename(run_dir / ("standalone" + suffix))
    source.unlink()
    linker.unlink()
    for _ in range(3):
        run(app, "n", status=7)
        run(app, "x", "two", status=9)
    assert list(run_dir.iterdir()) == [app]

    output.write_bytes(b"preserve previous build")
    for invalid in [
        "int whale_program( {",
        "int missing_entry(void) { return 0; }",
        "extern int missing(void); int whale_program(void) { return missing(); }",
        "static char large[64 * 1024 * 1024]; int whale_program(void) { return large[1]; }",
    ]:
        source.write_text(invalid, encoding="ascii")
        assert run(tool, source, output, status=1)
        assert output.read_bytes() == b"preserve previous build"
print("host linker tests passed")
