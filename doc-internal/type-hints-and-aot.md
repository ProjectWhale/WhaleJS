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
