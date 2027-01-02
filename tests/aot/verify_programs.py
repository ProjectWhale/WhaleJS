"""Compile the JS regression corpus and compare real executables with the interpreter."""

from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory


BIN = Path(sys.argv[1]).resolve()
EXE = ".exe" if os.name == "nt" else ""
TESTS = Path(__file__).resolve().parents[1]


def run(args, **kwargs):
    process = subprocess.run(args, text=True, errors="replace", capture_output=True,
                             timeout=120, **kwargs)
    if process.returncode:
        raise RuntimeError(f"{args} exited {process.returncode}\n"
                           f"{process.stdout[:1000]}\n{process.stderr[:2000]}")
    return process.stdout.strip()


def check(script):
    env = {k: v for k, v in os.environ.items() if not k.startswith("WHALE_")}
    with TemporaryDirectory(dir="temp", prefix="aot-program-") as work:
        dest = Path(work).resolve() / "program"
        report = run([BIN / ("whalec" + EXE), script, "-o", dest, "--cc", "gcc"], env=env)
        counts = re.search(r"(\d+) conservative, (\d+) interpreted", report)
        if not counts or int(counts[1]) == 0 or int(counts[2]) != 0:
            raise RuntimeError(f"{script.name} missing native bodies: {report}")
        expected = run([BIN / ("whalejs" + EXE), script], env={**env, "WHALE_JIT_SKIP": "*"})
        actual = run([str(dest) + EXE], env=env, cwd=work)
        outputs = {"gcc": actual}
        if (BIN / ("whale-link" + EXE)).is_file():
            isolated = {**env, "PATH": ""}
            run([BIN / ("whalec" + EXE), script, "-o", dest], env=isolated)
            outputs["bundled"] = run([str(dest) + EXE], env=isolated, cwd=work)
        for driver, result in outputs.items():
            if script.name == "fib.js":
                # Only compare fib(n), excluding the wall-clock measurement.
                expected, result = [re.sub(r" \d+ms$", "", s) for s in (expected, result)]
            if expected != result:
                raise RuntimeError(f"{script.name} ({driver}): expected {expected!r}, got {result!r}")
        return f"{script.name} OK ({counts[1]} conservative)"


if __name__ == "__main__":
    Path("temp").mkdir(exist_ok=True)
    scripts = sorted((TESTS / "whale").glob("*.js")) + sorted((TESTS / "stress").glob("*.js"))
    failures = 0
    with ThreadPoolExecutor(max_workers=3) as pool:
        jobs = [pool.submit(check, s) for s in scripts]
        for job in jobs:
            try:
                print(job.result(), flush=True)
            except (RuntimeError, subprocess.TimeoutExpired, OSError) as err:
                print(err, file=sys.stderr, flush=True)
                failures += 1
    print(f"AOT programs: {len(scripts) - failures}/{len(scripts)} passed")
    sys.exit(int(bool(failures)))
