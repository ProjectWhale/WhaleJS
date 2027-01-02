# TinyCC in the engine and in the AOT extension

The engine builds `src/tcc/whale_tcc_iface.c` for native JIT targets.
That translation unit defines `WHALE_TCC_JIT_ONLY` before including
`libtcc.c`. The engine feeds typed tokens through `whale_next_token`.
Keep identifier interning, token pushback and replay, type checking,
native code generation and in-memory relocation. JS and Wasm share the
engine's process-wide compiler state and relocation generation.
The external GCC option still needs to load relocatable ELF or COFF
objects. No engine entry point accepts C source, command line options,
linker scripts, libraries or executable output paths.

The optional AOT extension builds `src/tcc/whale_tcc_aot.c` for the
native image writer. Its TinyCC globals have internal linkage. Each call
to the private `JS_WhaleLinkImage` consumes a NUL-terminated source
buffer and a terminated array of host symbol addresses. The text and
data destinations are supplied by the caller, together with their
target virtual addresses. The image writer resolves symbols against
that array and records data fixups without executing generated code.
Every call owns its compiler state and releases it on success or failure.
Each of the x86-64, ARM64 and i386-PE cross targets builds a separate
translation unit using `whale_tcc_object.inc`. They all use the same
source compiler and ELF section layout as the standalone driver.
The ELF writer can write into a caller-owned buffer. The three private
functions declared in `whale_tcc_object.h` produce ET_REL bytes with
`WHALE_AOT_NO_MAIN` defined. The caller releases these with `free`.
The standalone cross compiler uses `whale_tcc_driver.c` and has no
dependency on either engine or AOT compiler state.

## Regression checks

* Run `python tests/aot/verify_tcc_boundary.py LIBWHALEJS LIBWHALEJS_AOT`
  on unstripped engine and extension archives in a native JIT + AOT build.
  This inspects local and external definitions to catch accidental inclusion
  of the source lexer, file writer, or image linker in the engine.
* Link `tests/aot/test_tcc_boundary.c` against the AOT archive alone and
  run it to exercise multiple image builds and recovery from invalid input.
* Run the engine, Wasm and thread tests, including the optional
  `WHALE_TEST_GCC` branch, and run the native link tests with JIT disabled too.
