# Iteration, exceptions and JIT value flow

The two nested Babel-style loops in `tests/whale/jit-big-frame.js` exercise
three independent contracts. Test them together and also with a smaller
callback that can compile without creating a nested closure.

1. `OP_catch` allocates a JSValue slot. Its initialization is a complete
   statement, emitted before the try body. The stack type names this slot.
   No double expression or C temporary exists. A throwing call transfers
   ownership of the pending exception into the same slot before jumping to
   the handler. The bytecode stack snapshot must include the catch slot.
2. In `var row = step.value; visit(row)`, the call consumes the field through
   a local. The short consumer walk must follow the store and reload within
   the block. A parked value survives as the original JSValue, even when
   the field changes between an array, a string and a plain object.
   Reading it as a double sets deopt and produces zero, which must never
   become an argument to the next call.
3. A function literal in the constant pool can be uninstantiated bytecode.
   Passing its index to a helper that only accepts a callable will fail at
   runtime. Replaying a frame after advancing an iterator repeats observable
   work. Refuse unsupported closure lowering before running that frame.

Run the two scripts with normal dispatch and `WHALE_JIT_SKIP=*`. In a
diagnostic build use `WHALE_JIT_DUMP=2` and `WHALE_JIT_SRC_DUMP=<dir>` to
inspect the read, copy and call. Check for both output mismatches and TinyCC
token errors. With assertions enabled, also use `QJS_DUMP_FLAGS=4000` and
check process exit after runtime teardown. A bytecode profile owns a reference
for every shape in each active site, including repeated references across
sites. The GC must traverse precisely those edges.
