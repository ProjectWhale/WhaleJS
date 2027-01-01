# Type-informed compilation and offline artifacts

The engine owns no TS parser. JS_WhaleApplyTypeHints walks the compile-only
script's constant pools before execution. It copies up to eight argument
categories into the matching function bytecode. Names and arity are hints,
never identity. Ambiguous signatures are ignored. A mismatch cancels the
shorter warm-up. A hit still takes all ordinary type guards. JS_JIT_OFF
and the debug threshold override take precedence.

The optional whalejs-aot archive takes compiled global script bytecode,
including any hints, independently of how the script was produced. It writes
a C translation unit and a header. No input code runs at build time.
The generated file contains QuickJS bytecode for complete JS semantics plus
native numeric leaves from the **same** token generator as the live JIT.
Only straight-line numeric argument loads, integer literals and arithmetic
can cross the offline ABI. A conflicting TS parameter excludes that leaf.
No closures, atom ids, object slots, shape pointers, host machine addresses
or x64 dispatcher indices are serialized as native code. A non-number at
runtime takes the original JS function. Other functions can still get hot.

The loader pairs entries with their owning bytecode by constant-pool order
and checks arity. Only load artifacts from the same trusted build, as with
qjsc. Never read untrusted QuickJS bytecode. The generated C needs no host
headers for cross compilation. The bundled TinyCC drivers compile and link
ELF for x86_64 and AArch64. They are separate processes so a foreign object
cannot enter the live JIT linker. System libraries, CRT and target engine
archives belong to the target toolchain. The external GCC path supplies a
native executable with the optional AOT runtime and engine archives.

Tests must prove compile-only isolation, native execution on the first call,
incorrect-type fallback, safe handling of non-numeric functions, separate
JS and TS inputs, cross-architecture object and linker output, and errors
from the compiler. A non-JIT host may emit a bytecode-only artifact.

## Using whalec

For example, from the repository root on Linux x86-64 after `xmake -y`:

```sh
npm install --prefix temp --no-save --ignore-scripts typescript@5.9.3
bin=build/linux/x86_64/release
echo 'function twice(x: number) { return x * 2 } console.log(twice(21))' > temp/answer.ts
"$bin/whalec" temp/answer.ts -o temp/answer --cc gcc
./temp/answer
"$bin/whalec" temp/answer.ts -o temp/answer-arm --target arm64
```

The first program prints `42`. The second invocation writes
`answer-arm.c`, `answer-arm.h` and an AArch64 relocatable `answer-arm.o`.
For JS input Node and TypeScript are unnecessary. For TS input see
[the frontend](typescript.md) for compiler discovery and `--bridge` for
the path to a custom bridge. The CLI accepts a single global script.
Resolve ESM value imports in the host before passing a script to AOT.

Without either compiler option the output is just C and a header. Include
the header and call `whale_program(argc, argv)` from a C host, or define
`WHALE_AOT_MAIN` when compiling the generated C for a standalone entry point.
Link with `libwhalejs-aot.a` then `libwhalejs.a` for the destination ABI.
`--cc` searches beside the driver and in the SDK's `../lib` directory.
Use `--libdir` to select a different pair of archives. Use a matching build
of the engine on both sides of a cross-compilation.

`--target` runs a bundled `whale-tcc-*` driver with `-nostdlib -r`.
Targets are `x86_64`, `arm64` and `i386-pe`. TinyCC uses an ELF intermediate
even for i386 PE. Use the PE driver for the final Windows image. The SDK
does not ship foreign system libraries or a target sysroot.
