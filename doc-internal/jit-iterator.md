# Iteration, exceptions and JIT value flow

The two nested Babel-style loops in `tests/whale/jit-big-frame.js` exercise
four independent contracts. `tests/whale/jit-iterator.js` also checks the
smaller callback that can compile without creating a nested closure.

1. `OP_catch` allocates a JSValue slot. Its initialization is a complete
   statement, emitted before the try body. The stack type names this slot.
   No double expression or C temporary exists. A throwing call transfers
   ownership of the pending exception into the same slot before jumping to
   the handler. The bytecode stack snapshot must include the catch slot.
2. In `var row = step.value; visit(row)`, the call consumes the field through
   a local. The short consumer walk must follow the store and reload within
   the block. A parked value survives as the original JSValue, even when
   the field changes between an array, a string and a plain object.
   Strict equality uses the same representation for captured sentinels.
   If a numeric field read encounters a non-number, all cache paths exit
   the core immediately. The cold helper's zero must never reach a call.
3. A function literal in the constant pool can be uninstantiated bytecode.
   Passing its index to a helper that only accepts a callable will fail at
   runtime. Replaying a frame after advancing an iterator repeats observable
   work. Until captured locals are synchronized with interpreter cells,
   refuse `fclosure` and `fclosure8` inside an active handler when this
   frame has captured locals. Other callbacks can still compile.
4. The property-copy helper branches around key conversion for nullish
   receivers. At the join, both paths must name the same fresh key slot.
   The original argument can still be live. The write consumes copies of
   the receiver, key and value, and the expression returns the original
   value. An undefined result is valid, so the wrapper reserves the internal
   uninitialized tag for an unwritten result. When the property already
   exists, the descriptor's value must retain its original JSValue as the
   literal is materialized. A key conversion or setter that throws follows
   the same handler path as a throwing call.

Run both scripts and `tests/whale/jit-iterator-properties.js` with normal
dispatch and `WHALE_JIT_SKIP=*`. The property test observes 2,400 key
conversions and 900 throws from coercions or proxy setters. In a
diagnostic build use `WHALE_JIT_DUMP=2` and `WHALE_JIT_SRC_DUMP=<dir>` to
inspect the read, copy and call. Check for both output mismatches and TinyCC
token errors. With assertions enabled, also use `QJS_DUMP_FLAGS=4000` and
check process exit after runtime teardown. A bytecode profile owns a reference
for every shape in each active site, including repeated references across
sites. The GC must traverse precisely those edges. At teardown, cached
object shells must release their shapes before the last cycle collection.

The smaller script expects 8,800 visits, 400 thrown sentinel objects,
6,000 finally calls and 512 iterator closes. Returning `{done: true}` from
`return()` reuses a slot that may still own `this.metrics`. The struct
constructor replaces that slot via `JS_WhaleObjSlot` to release the old
reference. A leak here can pass every count and still fail at teardown.
