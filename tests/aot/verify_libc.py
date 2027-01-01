"""Link the same offline program against glibc and musl on Linux x86-64."""
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory


def run(*args):
    return subprocess.check_output(args, text=True, timeout=180).strip()


def build_musl(lib):
    # Keep the host build intact. The target only needs the offline runtime.
    lib.mkdir()
    for archive, sources in (
        ("libwhalejs.a", ("quickjs", "whale_jit", "dtoa", "libregexp",
                          "libunicode", "quickjs-libc")),
        ("libwhalejs-aot.a", ("whale_aot",)),
    ):
        objects = []
        for name in sources:
            obj = lib / (name + ".o")
            run("musl-gcc", "-std=c11", "-O1", "-D_GNU_SOURCE", "-DWHALE_JIT_OFF",
                "-Isrc", "-Isrc/tcc", "-Ithirdparty/tcc-runtime",
                "-c", f"src/{name}.c", "-o", obj)
            objects.append(obj)
        run("ar", "rcs", lib / archive, *objects)


def check_program(exe, loader):
    headers = run("readelf", "-lW", exe)
    if loader:
        assert loader in headers, (exe, headers)
    else:
        assert "INTERP" not in headers and "NEEDED" not in run("readelf", "-d", exe)
    result = run(exe)
    assert result == "42 7x 1 ready", (exe, result)
    print(f"{exe.name}: {result}", flush=True)


def verify(bin_dir, work):
    compiler = bin_dir / "whalec"
    musl = work / "musl"
    build_musl(musl)
    entry = work / "main.mjs"
    (work / "add.mjs").write_text("export function add(x, y) { return x + y }")
    entry.write_text("""
        import { add } from './add.mjs';
        let calls = 0;
        const value = { [Symbol.toPrimitive]() { calls++; return 7 } };
        console.log(add(40, 2), add(value, 'x'), calls, await Promise.resolve('ready'));
    """)
    app = work / "app"
    report = run(compiler, entry, "-o", app, "--target", "x86_64")
    assert "1 native," in report and "0 interpreted, 2 units" in report, report
    run("gcc", "-std=c11", "-nostdinc", "-fsyntax-only", app.with_suffix(".c"))
    host = work / "host.c"
    host.write_text('#include "app.h"\n'
                    'int main(int n, char **v) { return whale_program(n, v); }\n')
    for name, cc, lib, loader in (
        ("glibc", "gcc", bin_dir, "ld-linux-x86-64.so.2"),
        ("musl", "musl-gcc", musl, "ld-musl-x86_64.so.1"),
    ):
        exe = work / (name + "-gcc")
        run(compiler, entry, "-o", exe, "--cc", cc, "--libdir", lib)
        for ext in (".c", ".h"):
            assert app.with_suffix(ext).read_bytes() == exe.with_suffix(ext).read_bytes()
        check_program(exe, loader)
        # The object contains no CRT. Select the ABI at the final link.
        exe = work / (name + "-tinycc")
        inputs = (host, app.with_suffix(".o"), lib / "libwhalejs-aot.a",
                  lib / "libwhalejs.a", "-lm", "-lpthread", "-ldl")
        run(cc, "-std=c11", "-no-pie", *inputs, "-o", exe)
        check_program(exe, loader)
        if name == "musl":
            exe = work / "musl-static"
            run(cc, "-std=c11", "-static", *inputs, "-o", exe)
            check_program(exe, None)


if __name__ == "__main__":
    Path("temp").mkdir(exist_ok=True)
    with TemporaryDirectory(dir="temp", prefix="aot-libc-") as tmp:
        verify(Path(sys.argv[1]).resolve(), Path(tmp).resolve())
