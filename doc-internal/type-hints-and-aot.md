# Type-informed compilation and offline artifacts

The TS extension can check simple declarations locally or use an external
compiler for a full program. JS_WhaleApplyTypeHints walks the compile-only
script's constant pools before execution. It copies up to eight argument
categories into the matching function bytecode. Names and arity are hints,
never identity. Ambiguous signatures are ignored. A mismatch cancels the
shorter warm-up. A hit still takes all ordinary type guards. JS_JIT_OFF
and the debug threshold override take precedence. The
[typed bytecode API](typed-bytecode.md) also exposes local type information
to the host and both code generators.

The optional whalejs-aot archive accepts a compile-only script or a graph
of ES modules. It writes one C translation unit and a header without running
input code. The owner of an embedded application can provide a loader of
its own and call `JS_WhaleAOTEmitProgram` with the entry first, followed by
all imported modules in any order. A script can also use dynamic imports.
The input values are borrowed for this call. Each module has a distinct
name, the same logical name used by QuickJS when resolving imports.

For each unit, walk the entry (index 0) and child bytecode in depth-first
constant-pool order. Function indices restart in each unit. Generated C
symbol numbers are unique across the program. A function may have two
native entries. The numeric entry uses the JIT token generator for arithmetic
leaves and the [portable numeric backend](aot-numeric.md) for eligible loops,
conditionals and directly recursive functions.
The conservative entry operates on arbitrary JS values. It is selected
before any side effects on a numeric guard miss. A statically compiled
caller of direct eval keeps its native frame. Code created at runtime by
eval or the Function constructor uses the interpreter. A separate metadata
format supplies constants, closure layout and relocated atom slots. It omits
all static instructions. Missing native entries fail before evaluation.
The [conservative backend](aot-conservative.md) compiles control flow
and operation calls ahead of time, without opcode dispatch. Native code never
embeds host pointers, host atom IDs or JIT dispatcher indices.

The target loads only the embedded units. It installs the module loader
before reading the entry, because reading a QuickJS module recursively
resolves imports. QuickJS caches the module before resolving its imports,
including cycles. The entry gets `import.meta.main`, dependencies do not.
Top-level await and module rejection use the same promise handling as qjs.
Runtime JIT is disabled so a test cannot accidentally warm up a missing
offline specialization. The compilation report separates fast paths,
conservative functions and frames that retain the interpreter.

The loader pairs entries with their owning function by constant-pool order
and checks arity. Only load artifacts from the same trusted build, as with
qjsc. Never read untrusted QuickJS bytecode. The generated C needs no host
headers for cross compilation. The bundled TinyCC drivers compile and link
ELF for x86_64 and AArch64. They are separate processes so a foreign object
cannot enter the live JIT linker. System libraries, CRT and target engine
archives belong to the target toolchain. The external GCC path supplies a
native executable with the self-contained AOT archive. The [bundled
linker](aot-link.md) can produce a host executable directly on x86-64 and
ARM64 Windows and Linux.

Tests must prove compile-only isolation, native execution on the first call,
incorrect-type fallback, safe handling of non-numeric functions, separate
JS and TS inputs, cross-architecture object and linker output, and errors
from the compiler. Tests also delete the input files before executing the
program, verify a cyclic graph and check that a shared dependency runs once.
Run `python3 tests/aot/verify_programs.py "$bin"` to compare executables
for the JS regressions and stress programs against the interpreter.

## Using whalec

For example, from the repository root on Linux x86-64 after `xmake -y`:

```sh
mkdir -p temp
bin=build/linux/x86_64/release
echo 'function twice(x: number) { return x * 2 } console.log(twice(21))' > temp/answer.ts
"$bin/whalec" temp/answer.ts
./temp/answer
"$bin/whalec" temp/answer.ts -o temp/answer-arm --target arm64
```

The first program prints `42`. The second invocation writes
`answer-arm.c`, `answer-arm.h` and an AArch64 relocatable `answer-arm.o`.
For JS input Node and TypeScript are unnecessary. For TS input see
[the frontend](typescript.md) for compiler discovery and `--bridge` for
the path to a custom bridge. Pass `--ts simple` to use only the C frontend.
An unsupported construct in this mode is a diagnostic.

Use `whalec main.mjs -o app --cc gcc` to compile the entire static import
graph. `--module` selects ESM explicitly for inputs such as a plain JS
entry with top-level await. Additional module paths after the entry include
modules used only by dynamic imports. For example, `whalec main.mjs lazy.mjs
-o app` makes `import("./lazy.mjs")` available to the application. The CLI
uses file paths and QuickJS relative resolution. Node package lookup and
other host-specific resolution policies belong to the embedding host.
For a rewritten TS import ending in .js the compiler can also load the
corresponding .ts source if there is no .js file. No source files are
needed at execution time.

The default output stem is the source path without its extension. Pass
`--emit-c` to stop after writing C and a header. A standalone main is included
by default. For embedding, compile with `-DWHALE_AOT_NO_MAIN`, include the
header and call `whale_program(argc, argv)`. Link with `libwhalejs-aot.a`
for the destination ABI and the system libraries required by that platform.
`--cc` searches beside the driver and in the SDK's `../lib` directory.
Use `--libdir` to select a different archive directory. Use a matching build
of the engine on both sides of a cross-compilation.
See [Linux libc](aot-libc.md) for linking against glibc and musl. Both
compiler paths use the same generated C. Final linking requires matching
runtime libraries for the selected target and libc.

`--target` runs a bundled `whale-tcc-*` driver with `-nostdlib -r`.
Targets are `x86_64`, `arm64` and `i386-pe`. TinyCC uses an ELF intermediate
even for i386 PE. A matching bundled host also produces an executable unless
`--emit-obj` is specified. The SDK
does not ship foreign system libraries or a target sysroot.
