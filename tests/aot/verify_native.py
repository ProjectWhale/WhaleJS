"""Issue 5. Compare self-contained native images, GCC and a separate JS engine."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

BIN = Path(sys.argv[1]).resolve()
EXE = ".exe" if os.name == "nt" else ""
WH = BIN / ("whalec" + EXE)
EMPTY = {**os.environ, "PATH": "", "WHALE_TYPESCRIPT": "missing"}
FIB = """function fib(n: number) {
  if (n < 2) return 1;
  return fib(n-1) + fib(n-2)
}

console.log(fib(40))"""


def run(*args, isolated=False, cwd=None, success=True):
    p = subprocess.run(args, capture_output=True, text=True, timeout=120,
                       cwd=cwd, env=EMPTY if isolated else None)
    assert (p.returncode == 0) == success, (args, p.returncode, p.stdout, p.stderr)
    return p.stdout.strip(), p.stderr.strip()


def check(root, name, expected):
    binary = root / (name + EXE)
    data = binary.read_bytes()
    assert data.startswith(b"MZ" if EXE else b"\x7fELF")
    # Transport only this file into an empty directory and execute without PATH.
    with TemporaryDirectory(dir=root) as stage:
        standalone = Path(shutil.copy2(binary, stage))
        out, _ = run(standalone, cwd=stage, isolated=True)
        assert out == expected, (binary, out, expected)


def verify(root):
    # The executable and all three object backends must work in a directory
    # with no SDK, runtime template, external compiler or sibling tools.
    compiler = Path(shutil.copy2(WH, root))
    (root / "solo.js").write_text("console.log(42)")
    run(compiler, "solo.js", cwd=root, isolated=True)
    check(root, "solo", "42")
    for target in ("x86_64", "arm64", "i386-pe"):
        run(compiler, "solo.js", "--target", target, "--emit-obj", cwd=root, isolated=True)
        assert (root / "solo.o").read_bytes()[:4] == b"\x7fELF"
        (root / "solo.o").unlink()
    (root / "fib.ts").write_text(FIB)
    report, _ = run(WH, "fib.ts", cwd=root, isolated=True)
    assert "1 native," in report and "0 interpreted" in report, report
    check(root, "fib", "165580141")
    run(WH, "fib.ts", "--cc", "gcc", "-o", "fib-gcc", cwd=root)
    check(root, "fib-gcc", "165580141")

    (root / "calc.ts").write_text("function add(n) { n+1 }")
    _, err = run(WH, "calc.ts", "--ts", "simple", cwd=root, isolated=True)
    assert "warning" in err and "any" in err, err
    check(root, "calc", "")
    source = (root / "calc.c").read_text()
    assert "int main(" in source and "whale_core_" in source
    # A native metadata unit has a distinct format, and no instruction
    # buffer that QuickJS's ordinary bytecode reader could execute.
    version = re.search(r"metadata_0\[\] = \{\s*(\d+),", source)
    assert version and int(version[1]) & 128
    assert "whale_op_" not in source and "whale_js_add(f," in source
    # Exactly one WhaleJS archive, no includes or library from the build tree.
    shutil.copy2(BIN / "libwhalejs-aot.a", root)
    flags = [] if EXE else ["-lm", "-lpthread", "-ldl"]
    run("gcc", "calc.c", "-L.", "-lwhalejs-aot", "-O2", "-s", *flags,
        "-o", "single" + EXE, cwd=root)
    check(root, "single", "")
    (root / "effects.js").write_text("""
        function add(n) { n + 1 }
        let hits = 0;
        const value = { [Symbol.toPrimitive]() { hits++; return 2 } };
        console.log(add(3), add(value), hits);
        function fib(n) { if (n < 2) return 1; return fib(n-1) + fib(n-2) }
        const original = fib;
        fib = () => 7;
        console.log(original(3));
    """)
    run(WH, "effects.js", cwd=root, isolated=True)
    check(root, "effects", "undefined undefined 1\n14")

    for file in Path(__file__).with_name("ledger").iterdir():
        shutil.copy2(file, root)
    shutil.copy2(root / "main.ts", root / "oracle.mjs")
    expected, _ = run("node", "oracle.mjs", cwd=root)
    assert expected.startswith("[20000,"), expected
    for name, options in (("offline", ["--ts", "simple"]), ("full", ["--cc", "gcc"])):
        report, _ = run(WH, "main.ts", "-o", name, *options, cwd=root,
                        isolated=name == "offline")
        assert "0 interpreted, 2 units" in report, report
        generated = (root / (name + ".c")).read_text()
        assert "whale_op_" not in generated and "goto L" in generated
    for name in ("main.ts", "oracle.mjs", "rates.mjs"):
        (root / name).unlink()
    for name in ("offline", "full"):
        check(root, name, expected)
    print("AOT: fib(40), implicit any, single archive, side effects and 20,000 entries", expected)


if __name__ == "__main__":
    Path("temp").mkdir(exist_ok=True)
    with TemporaryDirectory(dir="temp", prefix="native aot ") as tmp:
        verify(Path(tmp).resolve())
