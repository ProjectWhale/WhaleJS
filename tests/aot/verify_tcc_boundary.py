"""Check the native JIT and AOT archives before linking or stripping."""
import os
import re
import subprocess
import sys
from collections import Counter


def symbols(path, *options):
    output = subprocess.check_output(
        [os.getenv("NM", "nm"), *options, path], text=True, errors="replace"
    )
    # Accept Mach-O's C prefix, PE/ELF symbols and compiler-generated clones.
    names = Counter()
    for line in output.splitlines():
        match = re.match(r"^\s*[0-9a-fA-F]+\s+[A-Za-z]\s+_?(\w+)(?:\..*)?$", line)
        if match:
            names[match[1]] += 1
    return names


def check(path, required, excluded, *options):
    names = symbols(path, *options)
    missing = sorted(required - names.keys())
    leaked = sorted(excluded & names.keys())
    duplicates = sorted(sym for sym in required if options and names[sym] > 1)
    if missing or leaked or duplicates:
        raise SystemExit(f"{path}: missing {missing}, unexpected {leaked}, duplicate {duplicates}")


engine, extension = sys.argv[1:]
jit = {"JS_WhaleCompileTokens", "tcc_new", "tcc_relocate", "tcc_reloc_generation"}
offline = {
    "JS_WhaleLinkImage", "JS_WhaleRenderNumeric", "JS_WhaleRenderConservative",
    "JS_WhaleVisitAOTFunctions", "JS_WhaleAOTBuild", "JS_WhaleTccObjectX86_64",
    "JS_WhaleTccObjectARM64", "JS_WhaleTccObjectI386PE",
}
check(engine, jit, offline | {
    "whale_safe_position",
    "tcc_compile_string", "tcc_define_symbol", "tcc_preprocess", "next_nomacro1",
    "tcc_load_ldscript", "tcc_load_archive", "tcc_parse_args", "tcc_output_file",
    "elf_output_file", "pe_write", "tcc_run", "JS_WhaleIrAdd2C",
})
check(extension, offline | jit, {"tcc_compile_string", "tcc_output_file"}, "-g")
print("TinyCC engine/AOT symbol boundary passed")
