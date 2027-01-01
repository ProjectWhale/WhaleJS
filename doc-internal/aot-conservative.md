# Conservative offline code generation

`JS_WhaleVisitAOTFunctions` walks a compile-only script or module, starting
at its entry point and then visiting nested bytecode in constant-pool order.
The ordinary visitor continues to enumerate children only. Each function
can bind a numeric leaf and a conservative C entry. The latter takes one
opaque engine frame, so generated code needs no target-specific JSValue ABI.

The numeric guard runs before the frame has performed any observable work.
An argument mismatch or numeric deoptimization enters the conservative
body on an ordinary JS stack frame. A compiler built with JIT disabled
emits only conservative entries. A runtime built with JIT disabled can
still execute both kinds of precompiled entries. Objects, strings, Symbols,
BigInts and closures remain JSValues. Both compiled entries are trusted
code supplied by the embedder.

Each conservative body is a C control-flow graph. Branches use fixed labels.
The compiler emits calls to individual operations with immediate constants,
and resolves atom operands through the loader's relocated atom metadata.
The engine builds the interpreter and the C operation helpers from the
same source. This keeps argument handling, exceptions, refcounts and
language conversions in sync. A generated function never fetches an opcode.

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
