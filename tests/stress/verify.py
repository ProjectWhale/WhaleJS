"""Compare real workloads across Node, the interpreter and both JIT schedules."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys


HERE = Path(__file__).resolve().parent
FALLBACK = re.compile(r"whale jit: (\d+) compilation\(s\) failed")
DIAGNOSTIC = re.compile(r"\[(?:tokerr|tcc-err)\]|whale jit: .*?(?:error:|failed:)")


def run(engine, script, switches, timeout, strict):
    # A developer's local bisect settings must not silently disable the test.
    env = {k: v for k, v in os.environ.items() if not k.startswith("WHALE_")}
    env.update(switches)
    result = subprocess.run(
        [engine, script], env=env, timeout=timeout, capture_output=True,
        text=True, encoding="utf-8", errors="replace",
    )
    fallback = sum(map(int, FALLBACK.findall(result.stderr)))
    if result.returncode or DIAGNOSTIC.search(result.stderr) or (strict and fallback):
        raise ValueError(f"exit {result.returncode}, stderr:\n{result.stderr[:3000]}")
    return json.loads(result.stdout), fallback


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("whalejs", type=Path, help="path to the WhaleJS CLI")
    parser.add_argument("--timeout", type=float, default=60, help="seconds per process")
    parser.add_argument("--strict", action="store_true", help="reject safe fallback too")
    args = parser.parse_args()
    whale = args.whalejs.resolve()
    modes = [
        ("interpreter", {"WHALE_JIT_SKIP": "*"}),
        ("default", {}),
        ("early", {"WHALE_JIT_HOT": "1"}),
    ]
    failures = 0
    for name in ("events.js", "views.js"):
        script = HERE / name
        try:
            expected, _ = run("node", script, {}, args.timeout, True)
            if not isinstance(expected, dict) or not expected.get("checkpoints"):
                raise ValueError("missing reference checkpoints")
        except (OSError, ValueError, subprocess.TimeoutExpired) as err:
            print(f"{name} Node reference failed: {err}", file=sys.stderr)
            failures += 1
            continue
        for mode, switches in modes:
            try:
                actual, count = run(whale, script, {"WHALE_JIT_VERBOSE": "1", **switches},
                                    args.timeout, args.strict)
                if actual != expected:
                    raise ValueError(f"expected {expected}, got {actual}")
                print(f"{name} {mode}: ok, {count} fallbacks, {actual}")
            except (OSError, ValueError, subprocess.TimeoutExpired) as err:
                print(f"{name} {mode} failed: {err}", file=sys.stderr)
                failures += 1
    return int(bool(failures))


if __name__ == "__main__":
    sys.exit(main())
