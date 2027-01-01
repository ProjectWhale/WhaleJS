"""Run each regression in a fresh process so shared JIT state cannot mask a failure."""
import os
from pathlib import Path
import subprocess
import sys


def check(engine, script, mode, options):
    env = {k: v for k, v in os.environ.items() if not k.startswith("WHALE_")}
    env.update(WHALE_JIT_VERBOSE="1", **options)
    result = subprocess.run([engine, script], env=env, text=True, errors="replace",
                            capture_output=True, timeout=90)
    diagnostics = result.stderr
    bad = any(marker in diagnostics for marker in
              ("[tokerr]", "[tcc-err]", "failed:", "Assertion failed", "error:"))
    if mode == "default" and script.name in {
        "jit-big-frame.js", "jit-lexical.js", "jit-eval.js", "jit-iterator-properties.js"
    }:
        bad |= "compilation(s) failed" in diagnostics
    if result.returncode or bad:
        sys.exit(f"{script.name} ({mode}) exited {result.returncode}\n"
                 f"{result.stdout}\n{diagnostics[:3000]}")
    return "compilation(s) failed" in diagnostics


if __name__ == "__main__":
    engine = Path(sys.argv[1]).resolve()
    scripts = sorted(Path(__file__).parent.glob("*.js"))
    for mode, options in (("default", {}), ("interpreter", {"WHALE_JIT_SKIP": "*"}),
                          ("early", {"WHALE_JIT_HOT": "1"})):
        fallback = [s.name for s in scripts if check(engine, s, mode, options)]
        print(f"{mode}: {len(scripts)} passed, scripts with fallback: {fallback}")
