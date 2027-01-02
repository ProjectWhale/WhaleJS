"""Exercise portable numeric C and the guards around the generated body."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


BIN = Path(sys.argv[1]).resolve()
EXE = ".exe" if os.name == "nt" else ""


def run(*args):
    p = subprocess.run(args, capture_output=True, text=True, timeout=60)
    if p.returncode:
        raise RuntimeError(f"{args} exited {p.returncode}\n{p.stdout}\n{p.stderr}")
    return p.stdout.strip()


def compile_run(d, file, source, expected):
    script = d / file
    script.write_text(source, encoding="utf-8")
    out = script.with_suffix("")
    report = run(BIN / ("whalec" + EXE), script, "--ts", "simple",
                 "-o", out, "--cc", "gcc", "--libdir", BIN)
    actual = run(str(out) + EXE)
    assert actual == expected, (actual, expected, report)
    return out.with_suffix(".c").read_text(), report


Path("temp").mkdir(exist_ok=True)
with tempfile.TemporaryDirectory(dir="temp", prefix="numeric ") as temp:
    d = Path(temp).resolve()
    source, report = compile_run(d, "fib.ts", """
        function fib(n: number) {
          if (n < 2) return 1;
          return fib(n-1) + fib(n-2)
        }
        console.log(fib(40))
    """, "165580141")
    assert "1 native" in report, report
    # The body must contain two direct calls in addition to its definition
    # and the initial call from the unboxed entry.
    assert source.count("whale_numeric_1(") == 4
    assert "whale_op_" not in source

    source, report = compile_run(d, "calc.ts", """
        function add(n: number) { n+1 }
        console.log(add(41) === undefined)
    """, "true")
    assert "1 native" in report and "whale_op_" not in source, report
    assert " + 1.0" in source and "*deopt = -1" in source

    source, report = compile_run(d, "loops.js", """
        function sum(n) {
            let total = 0;
            for (let i = 0; i < n; i++) {
                if (i === 3) continue;
                if (i > 9) break;
                total += i;
            }
            return total;
        }
        function twice(n) {
            let value = 0;
            while (n > 0) { value += 2; n-- }
            return value;
        }
        function truth(n) { if (n) return 7; return -1 }
        function smaller(n) { return n < 2 }
        function mixed(n) { if (n < 0) return; return n+1 }
        console.log(sum(40), twice(21), truth(NaN), truth(-0), truth(Infinity),
                    smaller(3) === false, smaller(1) === true,
                    mixed(-1) === undefined, mixed(2));
    """, "42 42 -1 -1 7 true true true 3")
    assert "5 native" in report, report

    source, report = compile_run(d, "numbers.js", """
        function weighted(n, x) { if (n <= 0) return x; return weighted(n-1, x * 2) }
        function change(n) { if (n > 0) return n + n++ + (++n) + n; return 0 }
        function signed(n) { if (n < 1) return 1/n; return signed(+0) - signed(-0) }
        function scaled(x) { if (x < 0) return x*0.01; return x*1.25 }
        function flag(x) { if (x) return true; return false }
        console.log(weighted(12, 1), change(5), signed(1),
                    scaled(8), scaled(-100), flag(1) === true, flag(NaN) === false);
    """, "4096 24 Infinity 10 -1 true true")
    assert "5 native" in report, report

    # Failed speculation must preserve JS coercions, exceptions, undefined
    # locals and the observation order of global accessors.
    compile_run(d, "guards.js", """
        function add(n) { n + 1 }
        let reads = 0;
        add({ valueOf() { reads++; return 2 } });
        try { add({ valueOf() { reads++; throw Error('coercion') } }) }
        catch (e) { console.log(e.message, reads) }
        function branch(n) { if (n) return n+1; return 1 }
        function unset(n) { var x; if (n) x = 9; return x }
        function early(n) { if (n) return x; let x = 10; return x }
        try { early(1) } catch (e) { console.log(e.name) }
        console.log(branch("4"), branch(), unset(0) === undefined, unset(1));
        function fib(n) { if (n < 2) return 1; return fib(n-1)+fib(n-2) }
        const saved = fib;
        console.log(saved(10), saved(3.5));
        fib = () => 30;
        console.log(saved(10));
        function changed() {
            function recurse(n) { if (n < 1) return 2; return recurse(n-1)+2 }
            const saved = recurse;
            const first = saved(10);
            recurse = () => 40;
            return first + saved(10);
        }
        console.log(changed());
        function indirect(n) { if (n < 1) return 7; return hook(n-1)+1 }
        let hits = 0;
        Object.defineProperty(globalThis, "hook", {
            get() { hits++; return indirect }
        });
        console.log(indirect(0), indirect(3), hits);
        function depth(n) { if (n < 1) return 0; return depth(n-1)+1 }
        console.log(depth(80));
        for (const n of [NaN, Infinity, 1e100]) {
            try { depth(n) } catch (e) { console.log(e.name) }
        }
    """, "coercion 2\nReferenceError\n41 1 true 9\n89 3\n60\n64\n7 10 3\n80" +
         "\nRangeError" * 3)
    print("AOT numeric functions, recursion, loops and binding guards OK")
