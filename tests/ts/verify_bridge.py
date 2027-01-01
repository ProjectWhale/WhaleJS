"""Exercise the selected official compiler independently of the built-in parser."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
BRIDGE = ROOT / "tools/whale_ts.cjs"


def compile_ts(file, expected, error=None, *, bridge=BRIDGE, env=None):
    p = subprocess.run(["node", bridge, file], cwd=ROOT, env=env, capture_output=True, timeout=60,
                       text=True, encoding="utf-8", errors="replace")
    if error:
        assert p.returncode and not p.stdout and error in p.stderr, (file, p)
        return
    assert not p.returncode and not p.stderr, (file, p)
    result = json.loads(p.stdout)
    assert result["version"] == 1 and result["compiler"] == expected, result
    hints = {row["name"]: row["args"] for row in result["hints"]}
    assert len(hints) == len(result["hints"])
    variables = {(row["owner"], row["name"]): row["type"] for row in result["locals"]}
    assert len(variables) == len(result["locals"]), result["locals"]
    return result["js"], hints, variables


def verify(version):
    package = Path(os.environ["WHALE_TYPESCRIPT"]).resolve()
    actual = subprocess.check_output(["node", package / "bin/tsc", "--version"],
                                     timeout=30, text=True).strip()
    assert actual == f"Version {version}", actual
    js, hints, variables = compile_ts(HERE / "sample.ts", version)
    assert variables[None, "total"] == "number", variables
    assert hints == {
        "square": ["number"], "coldSquare": ["number"],
        "tag": ["string", "boolean", "object", "bigint"],
        "increment": ["number", "unknown"],
        "mix": ["number", "unknown", "unknown", "unknown"],
    }, hints
    # Only execute this known fixture, after the bridge exits.
    output = subprocess.check_output(["node", "-"], text=True, timeout=15,
                                     input=js + "\nconsole.log(total)")
    assert output.strip() == "39", output
    js, hints, variables = compile_ts(HERE / "module.ts", version)
    assert hints == {"subtotal": ["object"]} and "export function subtotal" in js
    assert variables == {(None, "invoice"): "number"}, variables
    _, hints, variables = compile_ts(HERE / "locals.ts", version)
    assert hints == {"subtotal": ["object"], "fee": ["number"], "ambiguous": ["number"]}, hints
    assert variables == {
        (None, "line"): "object", (None, "invoice"): "number", (None, "fee"): "object",
        ("subtotal", "line"): "number", ("subtotal", "paid"): "boolean",
        ("subtotal", "label"): "string", ("render", "formatted"): "string",
        ("fee", "total"): "bigint", ("outer", "active"): "boolean",
        ("nested", "active"): "string",
    }, variables
    compile_ts(HERE / "error & spaces.ts", version, "TS2322")

    (ROOT / "temp").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ROOT / "temp", prefix="bridge & ") as tmp:
        folder = Path(tmp)
        source = folder / "main & test.ts"
        js_file = source.with_suffix(".js")
        js_file.write_text("preserve")
        source.write_text("throw new Error('do not execute this source');")
        js, hints, variables = compile_ts(source, version)
        assert "do not execute this source" in js and not hints and not variables
        source.write_text("const a = ;")
        compile_ts(source, version, "TS1109")
        assert js_file.read_text() == "preserve"
        assert set(folder.iterdir()) == {source, js_file}

        # Resolve a runtime import but return only the entry, even if the
        # caller's own project disables emit.
        (folder / "tsconfig.json").write_text('{"compilerOptions":{"noEmit":true}}')
        (folder / "dep.ts").write_text("export const value: number = 42;")
        source.write_text('import {value} from "./dep.ts";\n'
                          'export function echo(x: typeof value) { return x + value; }')
        js, hints, variables = compile_ts(source, version)
        assert not variables, "leaked a dependency's variables"
        assert hints == {"echo": ["number"]} and "./dep.js" in js and "42" not in js
        assert js_file.read_text() == "preserve" and not (folder / "dep.js").exists()
    print(f"TypeScript {version}: diagnostics, argument and local types, JS emit passed")


def verify_build(version, out):
    bridge = out / BRIDGE.name
    assert bridge.read_bytes() == BRIDGE.read_bytes(), "stale whalec bridge"
    env = os.environ.copy()
    if Path(env["WHALE_TYPESCRIPT"]).resolve() == ROOT / "temp/node_modules/typescript":
        # A developer following the repository install instructions has no
        # override set when invoking the copy shipped beside whalec.
        del env["WHALE_TYPESCRIPT"]
    compile_ts(HERE / "module.ts", version, bridge=bridge, env=env)
    binary = out / ("whale_ts_test.exe" if os.name == "nt" else "whale_ts_test")
    subprocess.run([binary], cwd=ROOT, check=True, timeout=120)


if __name__ == "__main__":
    verify(sys.argv[1])
    if len(sys.argv) > 2:
        verify_build(sys.argv[1], Path(sys.argv[2]).resolve())
