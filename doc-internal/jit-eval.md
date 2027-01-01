# Direct eval requires a live interpreter frame

Both OP_eval and OP_apply_eval may inspect and mutate the caller's lexical
environment. A generated arithmetic core has unboxed locals and an operand
stack that does not mirror JSStackFrame. A generic opcode helper cannot
provide the caller's scope index or keep both versions of a local coherent.

Mark the affected frame during the existing stack analysis. When deserializing,
collect the same bit while relocating the atoms. Global declaration checks
also need the interpreter. For example, a hot loop at script level can trigger
compilation of the entire prologue, including OP_check_define_var, even if
the calls in that loop are all eligible. Reject
only the containing function at eligibility time, before eager compilation,
profile allocation and backedge counting. Leave the interpreter's identity
check, exception handling, argument ownership and spread behavior intact.
A wrapper returned by eval is independent and can still compile normally.

The regression covers the original CommonJS wrapper and checks direct and
spread eval with a changed binding, live captured variables, strict mode,
exceptions, and an effectful argument. The API test checks failure counters
for both freshly parsed and round-tripped bytecode.
