"""Exercise the packaged compiler, its two independent inputs and both linkers."""
import os
from pathlib import Path
import platform
import struct
import subprocess
import sys
import tempfile

BIN = Path(sys.argv[1]).resolve()
EXE = ".exe" if os.name == "nt" else ""
COMPILER = BIN / ("whalec" + EXE)


def run(*args, ok=True):
    p = subprocess.run(args, capture_output=True, text=True, timeout=90)
    if (p.returncode == 0) != ok:
        raise RuntimeError(f"{args} exited {p.returncode}\n{p.stdout}\n{p.stderr}")
    return p.stdout.strip()


def check_object(file, machine):
    data = file.read_bytes()
    assert data[:4] == b"\x7fELF" and data[5] == 1
    assert struct.unpack_from("<HH", data, 16) == (1, machine)
    assert b"whale_program" in data and b"JS_WhaleAOTRun" in data


Path("temp").mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(dir="temp", prefix="aot test ") as temp:
    d = Path(temp).resolve()
    script = d / "price.ts"
    script.write_text("""
        type Price = { amount: number };
        enum Factor { Double = 2 }
        function price(x: Price["amount"], fee: number) { return x * 2 + fee }
        function ratio(x: number) { return x / 2 }
        function combine(x: string, y: string) { return x + y }
        const asJS: any = price;
        console.log(price(8, Factor.Double), ratio(5), combine("a", "b"), asJS(4, "z"));
    """, encoding="utf-8")
    dest = d / "app"
    report = run(COMPILER, script, "-o", dest, "--cc", "gcc", "--libdir", BIN)
    assert "2 native, 3 type signatures" in report, report
    assert run(str(dest) + EXE) == "18 2.5 ab 8z"
    assert "whale_program" in dest.with_suffix(".h").read_text()
    source = dest.with_suffix(".c").read_text()
    # The enum initializer can precede the leaves in the constant pool.
    assert source.count("static double whale_core_") == 2
    assert "whale_wwx64" not in source

    js = d / "plain.js"
    js.write_text("function area(x,y){return x*y} console.log(area(6,7))")
    for target, machine in (("x86_64", 62), ("arm64", 183), ("i386-pe", 3)):
        out = d / target
        assert "1 native" in run(COMPILER, js, "-o", out, "--target", target)
        check_object(out.with_suffix(".o"), machine)
        # Resolve one definition from another file using TinyCC's -r linker.
        extra = d / "other.c"
        extra.write_text("extern int whale_program(int,char**); int call(void){return whale_program(0,0);}")
        linked = d / "linked.o"
        run(BIN / ("whale-tcc-" + target + EXE), "-nostdlib", "-r",
            out.with_suffix(".o"), extra, "-o", linked)
        check_object(linked, machine)
        assert b"call\x00" in linked.read_bytes()
        # Link a matching ELF output with the actual runtime and run it. This
        # catches ABI and relocation bugs that header inspection cannot see.
        native = {"x86_64": 62, "aarch64": 183}.get(platform.machine())
        if sys.platform == "linux" and machine == native:
            host = d / "main.c"
            host.write_text(f'#include "{target}.h"\n'
                            'int main(int n, char **v) { return whale_program(n, v); }')
            exe = d / "native"
            run("gcc", "-std=c11", "-no-pie", host, linked, BIN / "libwhalejs-aot.a",
                BIN / "libwhalejs.a", "-lm", "-lpthread", "-ldl", "-o", exe)
            assert run(exe) == "42"
        # A freestanding image exercises the final linker, including the
        # empty-GOT case. PE uses the target's _start and ELF exports a DSO.
        driver = BIN / ("whale-tcc-" + target + EXE)
        if target == "i386-pe":
            extra.write_text("int _start(void){return 42;}")
            image = d / "demo.exe"
            run(driver, "-nostdlib", extra, "-o", image)
            pe = image.read_bytes()
            assert pe[:2] == b"MZ"
            assert pe[struct.unpack_from("<I", pe, 60)[0]:][:6] == b"PE\0\0L\1"
        else:
            extra.write_text("int answer(void){return 42;}")
            image = d / "demo.so"
            run(driver, "-nostdlib", "-shared", extra, "-o", image)
            assert struct.unpack_from("<HH", image.read_bytes(), 16) == (3, machine)

    js.write_text("""
        function negativeZero() { return -0 }
        function neg(x) { return -x }
        function half() { return (1 + 2) / 2 }
        function folded() { return (1 * 3) / 2 }
        function infinity() { return 1 / 0 }
        function nan() { return 0 / 0 }
        function wide(x) { return 2147483647 * 2 + x }
        console.log(Object.is(negativeZero(), -0), Object.is(neg(0), -0), half(), folded(),
                    infinity() === Infinity, Number.isNaN(nan()), wide(1));
    """)
    assert "7 native" in run(COMPILER, js, "-o", dest, "--cc", "gcc")
    assert run(str(dest) + EXE) == "true true 1.5 1.5 true true 4294967295"
    run(COMPILER, js, "-o", dest, "--cc", "whale-no-such-compiler", ok=False)
    js.write_text("throw Error('must not execute during compilation')")
    assert "0 native" in run(COMPILER, js, "-o", dest, "--cc", "gcc")
    run(str(dest) + EXE, ok=False)
    js.write_text("function invalid(")
    run(COMPILER, js, "-o", dest, ok=False)
    print("AOT: native JS/TS, type guards, cross objects, relinking and errors OK")
