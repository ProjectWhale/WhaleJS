# Offline numeric functions

The AOT emitter asks `JS_WhaleRenderNumeric` for a second implementation of
each ordinary function with numeric or unknown argument hints. The engine
checks all actual arguments, their count and the call mode before using this
implementation. A guard miss takes the conservative implementation with the
original JS values. This is essential even for annotated TypeScript because a
caller can still pass an object with an observable coercion.

Straight-line arithmetic leaves keep the existing JIT C renderer. Bodies with
branches, numeric locals, loops, discarded results and direct recursive calls
can additionally use the portable numeric renderer. It reads the same QuickJS
opcodes and validated stack depths as the JIT. It emits C expressions,
assignments and branches over doubles, with separate boolean and self-binding
types. Constant-pool numbers use QuickJS's locale-independent, round-tripping
decimal formatter in exponential notation so C sees a double even for whole
numbers. A branch across live expression temporaries, an unexpected operand
type, a captured local, an observable side effect or an unsupported opcode
rejects the specialization. No partially generated function is published.
An uninitialized local read leaves the numeric implementation before the
read. A bounded work counter limits loops and recursion. The engine uses the
ordinary JS path when an interrupt handler must be polled.

The numeric result status is 0 for a number, -1 for `undefined`, -2 for a
boolean and positive for a retry. QuickJS can omit the last `drop` before
`return_undef`. A live operand at this point is still a discarded expression.
The code generator must never turn it into a numeric return.

Direct calls are eligible only when all callee reads use one binding and the
arguments and results are numeric. The compiler reports -1 for a leaf, the
original position of a global read for atom relocation, or `-2 - slot`
for a closure slot. The entry table stores this value plus one as unsigned.
No opcode needs to survive at run time. At each entry the engine checks that
the global data property or the closure cell still holds the function object
being called. This uses the loaded function's metadata, so the C artifact
embeds no host atom numbers, object identities or pointers. A getter or a
rebound function takes the ordinary path. The pure body cannot change its
binding between this check and a recursive call.

The native recursion depth is bounded independently of JS recursion. Pure
unary recursion can reuse results for small positive integer arguments in
an invocation-local table. Never key by a rounded, zero, infinite or NaN
argument. No result crosses the next entry guard or another JS context.

Run `python tests/aot/verify_numeric.py <packaged-bin-directory>` to check
the generated C, native recursion, return kinds and the guard failure paths.
