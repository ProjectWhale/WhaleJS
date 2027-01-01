"""Exercise the exact archives that CI uploads, outside the build tree."""

import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
from zipfile import ZipFile


def unpack(root, plat, arch, kind):
    archive, = Path("build/package").glob(f"whalejs-*-{plat}-{arch}-{kind}.zip")
    with ZipFile(archive) as z:
        assert z.testzip() is None
        for item in z.infolist():
            assert item.filename.startswith(archive.stem + "/") and item.file_size
            extracted = Path(z.extract(item, root))
            if os.name != "nt" and extracted.parent.name == "bin" and not extracted.suffix:
                mode = (item.external_attr >> 16) & 0o777
                assert mode & 0o111, item.filename
                extracted.chmod(mode)
    return root / archive.stem


def check_machine(path, plat, arch):
    # A MinGW installation can silently fall back to the host's gcc.
    data = path.read_bytes()
    if plat == "mingw":
        pe = struct.unpack_from("<I", data, 0x3c)[0]
        assert data[pe:pe + 4] == b"PE\0\0"
        expected = {"i386": 0x14c, "x86_64": 0x8664, "arm64": 0xaa64}
        assert struct.unpack_from("<H", data, pe + 4)[0] == expected[arch]
    elif plat == "linux":
        assert data[:4] == b"\x7fELF"
        assert struct.unpack_from("<H", data, 18)[0] == {"x86_64": 62, "arm64": 183}[arch]
    elif plat == "macosx":
        assert struct.unpack_from("<II", data) == (0xfeedfacf, 0x100000c)


def verify(plat, arch, cc):
    suffix = ".exe" if plat == "mingw" else ""
    with TemporaryDirectory() as temp:
        root = Path(temp)
        devel = unpack(root, plat, arch, "devel")
        preview = unpack(root, plat, arch, "preview")
        assert {p.name for p in preview.iterdir()} == {"bin", "licenses"}
        assert {p.name for p in (preview / "bin").iterdir()} == {
            name + suffix for name in ("whale_demo", "whale_wasm_demo", "whalejs")
        }
        for name in ("whalejs", "whalejs-wasm", "whalejs-aot", "whalejs-ts"):
            assert (devel / "lib" / f"lib{name}.a").is_file()
        for name in ("whalec", "whale-tcc-arm64", "whale-tcc-x86_64", "whale-tcc-i386-pe"):
            check_machine(devel / "bin" / (name + suffix), plat, arch)
        assert (devel / "bin/whale_ts.cjs").is_file()
        for path in (preview / "bin").iterdir():
            check_machine(path, plat, arch)
            args = [path]
            if path.name == "whalejs" + suffix:
                args.append(Path("tests/whale/fib.js").resolve())
            subprocess.run(args, check=True, cwd=root, timeout=60)

        # Link explicitly against the archive to avoid finding a system copy.
        demo = root / ("embed" + suffix)
        flags = (["-static", "-Wl,--stack,8388608", "-lpthread"]
                 if plat == "mingw" else ["-lm", "-lpthread", "-ldl"])
        subprocess.run([cc, "-std=c11", "-I", devel / "include", "examples/embed.c",
                        devel / "lib/libwhalejs.a", "-o", demo, *flags], check=True)
        subprocess.run([demo], check=True, cwd=root, timeout=60)


if __name__ == "__main__":
    verify(*sys.argv[1:])
