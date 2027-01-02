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
    elif plat in ("linux", "cross"):
        assert data[:6] == b"\x7fELF\x02\x01"
        expected = {"x86_64": 62, "arm64": 183, "riscv64": 243}
        assert struct.unpack_from("<H", data, 18)[0] == expected[arch]
    elif plat == "macosx":
        assert struct.unpack_from("<II", data) == (0xfeedfacf, 0x100000c)


def verify(plat, arch, cc):
    suffix = ".exe" if plat == "mingw" else ""
    runner = []
    if plat == "cross":
        assert arch == "riscv64"
        runner = ["qemu-riscv64", "-L", "/usr/riscv64-linux-gnu"]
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
        bundled = plat in ("mingw", "linux") and arch in ("x86_64", "arm64", "aarch64")
        if bundled:
            check_machine(devel / "bin" / ("whale-link" + suffix), plat, arch)
        assert (devel / "bin/whale_ts.cjs").is_file()
        for path in (preview / "bin").iterdir():
            check_machine(path, plat, arch)
            args = [*runner, path]
            if path.name == "whalejs" + suffix:
                args.append(Path("tests/whale/fib.js").resolve())
            subprocess.run(args, check=True, cwd=root, timeout=60)

        # Use explicit paths for both forms of the library. Do not let a
        # working static archive hide a broken import or shared library.
        flags = (["-static", "-Wl,--stack,8388608", "-lpthread"]
                 if plat == "mingw" else ["-lm", "-lpthread", "-ldl"])
        lib = devel / "lib"
        shared = {"mingw": "whalejs.dll", "macosx": "libwhalejs.dylib"}.get(plat, "libwhalejs.so")
        check_machine(lib / shared, plat, arch)
        dynamic = shared + ".a" if plat == "mingw" else shared
        loader = {"mingw": "PATH", "macosx": "DYLD_LIBRARY_PATH"}.get(plat, "LD_LIBRARY_PATH")
        env = os.environ.copy()
        env[loader] = str(lib) + (os.pathsep + env[loader] if env.get(loader) else "")
        for name in ("libwhalejs.a", dynamic):
            demo = root / ("embed" + suffix)
            defines = ["-DUSING_QJS_SHARED"] if name == dynamic else []
            subprocess.run([cc, "-std=c11", *defines, "-I", devel / "include",
                            "examples/embed.c", lib / name, "-o", demo, *flags], check=True)
            check_machine(demo, plat, arch)
            subprocess.run([*runner, demo], check=True, cwd=root, env=env, timeout=60)

        if runner:
            # No target Node.js or native compiler in the QEMU sysroot.
            return
        # Resolve the installed TS bridge next to whalec, outside the checkout.
        source = root / "answer.ts"
        source.write_text("function twice(x: number) { return 2 * x } console.log(twice(21))")
        subprocess.run([devel / "bin" / ("whalec" + suffix), source, "-o", root / "answer",
                        "--ts", "external", "--cc", cc], cwd=root, check=True, timeout=90)
        answer = subprocess.check_output([root / ("answer" + suffix)], cwd=root, timeout=60)
        assert answer.strip() == b"42", answer
        if bundled:
            env = {**os.environ, "PATH": "", "WHALE_TYPESCRIPT": "missing"}
            source.write_text("function inc(n: number) { return n + 1 } console.log(inc(42))")
            subprocess.run([devel / "bin" / ("whalec" + suffix), source],
                           cwd=root, env=env, check=True, timeout=90)
            source.unlink()
            answer = subprocess.check_output([root / ("answer" + suffix)], cwd=root,
                                             env=env, timeout=60)
            assert answer.strip() == b"43", answer


if __name__ == "__main__":
    verify(*sys.argv[1:])
