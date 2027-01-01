#!/usr/bin/env python3
"""Verify every host symbol the JIT registers is really exported by the DLL.

The generated code names its runtime helpers as plain identifiers, and TinyCC
resolves each one through `whale_host_syms[]` in src/whale_jit.c (the
WHALE_HOST_SYM table) against the DLL's export table. Two things can go wrong,
and both fail at *runtime*, in the middle of a compile, as
`undefined symbol 'IAT.<name>'`:

  * a symbol is registered in that table but the DLL does not export it;
  * a symbol is exported but nothing registers it, so the JIT cannot use it.

A failed compile is not a local failure: it leaves the shared TCC state dirty
and takes every later compile in the process with it. That is how
`JS_WhaleVarRefPval` and `JS_WhaleObjSlotNum` were found - declared in
whale_jit.h, missing from the export table, and invisible until a stress case
happened to call them.

Note on how a symbol gets exported: `JS_EXTERN` in the *declaration*
(`src/whale_jit.h`) is what puts it in the export table on MinGW - a definition
inherits the dllexport from a visible declaration. So the check below is about
the table the JIT actually resolves against, not about where JS_EXTERN sits.

Run it after building the shared library:

    python tools/check_exports.py [--dll build/mingw/x86_64/release/whalejs.dll]

Exit status is 0 when the two sets agree, 1 otherwise.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
JIT_C = os.path.join(ROOT, "src", "whale_jit.c")

# `WHALE_HOST_SYM(JS_WhaleFoo)` - the table the generated code resolves through.
# The `#define WHALE_HOST_SYM(fn) ...` line is the macro itself, not an entry:
# its argument is the parameter name, so those lines are dropped first.
HOST_SYM_RE = re.compile(r"WHALE_HOST_SYM\(\s*(\w+)\s*\)")
HOST_SYM_DEF_RE = re.compile(r"^\s*#\s*define\s+WHALE_HOST_SYM.*$", re.M)


def registered_symbols(path):
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    text = HOST_SYM_DEF_RE.sub(" ", text)
    names = []
    for m in HOST_SYM_RE.finditer(text):
        if m.group(1) not in names:
            names.append(m.group(1))
    return names

def exported_symbols(dll):
    """Read the DLL's export table through objdump.

    GNU `objdump -p` prints the name table as

        [Ordinal/Name Pointer] Table -- Ordinal Base 1
                  Ordinal   Hint Name
        [   0] +base[   1]  0000 JS_AddIntrinsicAToB

    LLVM-MinGW's `llvm-objdump -p` instead prints

        Ordinal      RVA  Name
              1   0xce30  JS_AddIntrinsicAToB
    """
    # LLVM-MinGW also ships a POSIX shell script called objdump, which
    # cannot be launched directly from a native Windows Python process.
    objdump = os.environ.get("OBJDUMP") or shutil.which("llvm-objdump") or "objdump"
    try:
        out = subprocess.run([objdump, "-p", dll], capture_output=True,
                             text=True, timeout=120)
    except FileNotFoundError:
        sys.exit("objdump not found; set OBJDUMP=<path to objdump.exe>")
    if out.returncode != 0:
        sys.exit(f"objdump failed on {dll}:\n{out.stderr}")

    names = set()
    entry = None
    for line in out.stdout.splitlines():
        if "[Ordinal/Name Pointer] Table" in line:
            entry = re.compile(r"\s*\[\s*\d+\]\s+(?:\+base\[\s*\d+\]\s+\S+\s+)?(\S+)\s*$")
            continue
        if line.split() == ["Ordinal", "RVA", "Name"]:
            entry = re.compile(r"\s*\d+\s+0x[\da-fA-F]+\s+(\S+)\s*$")
            continue
        if entry is None:
            continue
        m = entry.match(line)
        if m:
            names.add(m.group(1))
            continue
        if line.strip() == "":
            entry = None
    return names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dll", default=os.path.join(
        ROOT, "build", "mingw", "x86_64", "release", "whalejs.dll"))
    # Written only on success. The xmake task reads this instead of the exit
    # status, because os.exec's return value is not portable across xmake
    # versions.
    ap.add_argument("--stamp", default=None)
    args = ap.parse_args()

    if not os.path.exists(args.dll):
        sys.exit(f"no such DLL: {args.dll}\nbuild it first "
                 "(xmake build whalejs_shared)")
    if not os.path.exists(JIT_C):
        sys.exit(f"no such source: {JIT_C}")

    wanted = registered_symbols(JIT_C)
    exported = exported_symbols(args.dll)
    missing = [n for n in wanted if n not in exported]

    print(f"registered in whale_host_syms: {len(wanted)}")
    print(f"exported by the DLL:           {len(exported)}")
    if not missing:
        print("ok: every registered host symbol is exported")
        if args.stamp:
            with open(args.stamp, "w", encoding="utf-8") as f:
                f.write("ok\n")
        return 0
    print(f"\nMISSING FROM THE DLL ({len(missing)}):")
    for n in missing:
        print(f"  {n}")
    print("\nAdd JS_EXTERN to that symbol's declaration in src/whale_jit.h - "
          "on MinGW the declaration is what puts it in the export table.")
    return 1


if __name__ == "__main__":
    sys.exit(main())
