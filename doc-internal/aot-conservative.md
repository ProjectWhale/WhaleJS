# Conservative offline code generation

`JS_WhaleVisitAOTFunctions` walks a compile-only script or module, starting
at its entry point and then visiting nested bytecode in constant-pool order.
The ordinary visitor continues to enumerate children only. Each function
can bind a numeric specialization and a conservative C entry. The latter takes
one opaque engine frame. Its borrowed cells follow the target JSValue layout.

The numeric guard runs before the frame has performed any observable work.
An argument mismatch or numeric deoptimization enters the conservative
body on an ordinary JS stack frame. A compiler built with JIT disabled
emits only conservative entries. A runtime built with JIT disabled can
still execute both kinds of precompiled entries. Objects, strings, Symbols,
BigInts and closures remain JSValues. Both compiled entries are trusted
code supplied by the embedder.

Each conservative body is a C control-flow graph. Branches use fixed labels.
The compiler turns verified temporary indices into fixed C lvalues and emits
assignments, numeric operators, tests and jumps. Dynamic conversions and
property access call QuickJS primitives through `whale_native.h`. Less common
constructs such as eval, private fields and suspension use the shared C bodies
in `whale_operations.inc`. The emitter passes their operands explicitly and
publishes the current stack depth before the call. The loader restores atom
operands from a sparse map. Native units contain no instruction stream.
See [native compilation](aot-native.md) and [numeric guards](aot-numeric.md).

When adding an opcode, put its shared body in `src/whale_operations.inc`
and check its operand format in `src/whale_conservative_emit.inc`. The
generated C transports immediates as unsigned bit patterns. Restore the
operand's signed width before calculating a relative address or subtracting
from an index. The emitter validates branch targets against instruction
boundaries before writing a function. Add a resume label when an operation
can suspend and later re-enter the function.

The engine owns the frame and its exception unwind path. Only a handler,
a generator or async continuation, or a finally return can re-enter at
a continuation label. Normal calls start at the first block. Exceptions
never retry the function. An eval expression still needs the VM for source
that becomes available at runtime.

Verify numeric guard misses with both object mutation and string addition,
then test closure capture, indirect calls, control flow with iterator close,
throwing getters, finally blocks, dynamic eval, async suspension and module
entry points. Compile the generated C with JIT enabled and disabled.
