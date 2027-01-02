/*
 * WhaleJS JIT/AOT backend interface (implementation in whale_jit.c).
 *
 * The engine packs everything the code generator needs into JSWhaleFuncInfo, so
 * the generator never touches quickjs internals; the few internal services it
 * does need come through the JS_Whale* wrappers below (implemented by the
 * engine). Keeping the generator in its own translation unit means editing it
 * rebuilds a small file instead of all of quickjs.c.
 */
#ifndef WHALE_JIT_H
#define WHALE_JIT_H

#include <stdio.h>
#include "quickjs.h"

/* Observed property-access shapes for the function being compiled, or NULL. Set by
   the engine from the table it filled while the function was still interpreted.
   Opaque here: the record itself stays in quickjs.c, where JSShape is known. This is
   what replaces proving that an object's shape is stable - a call to something
   opaque may or may not change a shape and there is no list of such functions worth
   trusting, but the interpreted calls show what actually happened. */
JS_EXTERN int JS_WhaleProfShapes(const void *prof, unsigned pc,
                                 const void **out, int max);
/* The property atoms of a shape, in layout order, for laying out an unboxed struct. */
JS_EXTERN int JS_WhaleShapeFields(const void *shape, int *atoms, int max);

/* A loop, as the compiler saw it. QuickJS has no OP_for/OP_while: a loop is a
   backward jump, and the compiler knows exactly which jumps those are while it
   walks the graph for its own stack-size pass. Recording them there is
   authoritative - the generator does not have to infer a loop from an opcode
   stream, which is what makes the shape fragile.

   `head` is the jump target and `back` the jump itself, so `back > head`. `kind`
   says whether the backward jump is unconditional (a `for(;;)`/`do` back edge) or
   conditional (`while`/`for` test at the bottom). `exit` is the target the loop's
   head test jumps to when there is one, -1 otherwise: that is what `break` leaves
   through.

   Named WhaleLoopInfo, not WhaleLoop: the generator already has a WhaleLoop of its
   own, the buffer a loop body is assembled in before it is emitted. */
typedef struct WhaleLoopInfo {
    int head;
    int back;
    int exit;
    uint8_t kind;
} WhaleLoopInfo;

/* Bounded on purpose: a function with more loops than this keeps the first ones it
   saw, which only means the generator falls back to the goto path for the rest.
   Named ..._TABLE_MAX: the generator has its own WHALE_LOOP_MAX, the depth of its
   loop-body buffer. */
#define WHALE_LOOP_TABLE_MAX 64

typedef struct JSWhaleFuncInfo {
    const uint8_t *byte_code;
    const void *prof;   /* observed access shapes, or NULL */
    int byte_code_len;
    int is_normal;      /* func_kind == JS_FUNC_NORMAL */
    /* Resolved from a closure slot: the slot holds the very function being
       compiled, i.e. this is the recursive self-reference. Set by
       JS_WhaleVarRefFuncInfo only; zero elsewhere. */
    int is_self;
    int arg_count;
    int var_count;
    int stack_size;
    int var_ref_count;
    /* Number of closure slots this function's bytecode can name. This is the
       index space of get_var_ref/put_var_ref, and it is NOT var_ref_count:
       that one counts the function's own locals that its children captured.
       A function can have var_ref_count 0 and still read five enclosing
       variables, so anything that bounds closure indices must use this. */
    int closure_var_count;
    int cpool_count;
    const JSValue *cpool;
    /* The loops the compiler found in this function, or NULL when it found none.
       QuickJS has no OP_for/OP_while - a loop is a backward jump - and the pass that
       computes the stack size walks every jump target, so it records a back edge
       there. The generator is therefore told the loop instead of having to infer one
       from the opcode stream. */
    const WhaleLoopInfo *loops;
    int loop_count;
    /* Per-position operand-stack depth, from the engine's own stack-size pass.
       This is the authoritative answer to "what is sp at this bytecode offset";
       the generator otherwise infers sp by walking linearly, which is wrong at a
       target whose only incoming edge is a backward jump the scan has not
       reached yet. NULL when the engine did not record one. */
    const uint16_t *stack_level;
    int stack_level_len;
    int native_only; /* location map with no bytecode stream */
    /* Prefer the gcc backend for this function (set from the bytecode flag the
       embedder raised with JS_WhaleSetJitCcForFunction). The gcc backend only
       runs when a driver was named with JS_WhaleSetJitCc; otherwise, and for
       every function not so marked, the TinyCC backend stays. */
    int prefer_gcc;
    /* Compile the generic (unspecialized) fallback version: every speculation
       summary forced down (full-resolve IC, generic objects, double loop).
       Set by the version-table logic for the pinned fallback slot; the
       WHALE_GENERIC env forces it for measurement. */
    int generic;
    /* Advisory local annotations, borrowed for the duration of compilation. */
    const struct JSWhaleLocalInfo *local_types;
    int local_type_count;
} JSWhaleFuncInfo;

/* The optional offline compiler walks only compile-only bytecode. The
   callback borrows info for the call and can install a numeric leaf. */
typedef double (*JSWhaleNumericFn)(double *args, int *deopt);
/* Private writer/reader mode. Native units replace bytecode with atom
   relocations. A distinct version prevents ordinary bytecode loading. */
#define JS_WHALE_NATIVE_METADATA (1 << 12)
typedef int (*JSWhaleFunctionVisitor)(void *, JSContext *, const JSWhaleFuncInfo *,
                                     uint32_t, JSWhaleNumericFn *);
JS_EXTERN int JS_WhaleVisitFunctions(JSContext *ctx, JSValueConst compiled,
                                     JSWhaleFunctionVisitor visit, void *opaque);
JS_EXTERN int JS_WhaleRenderNumeric(JSContext *ctx, const JSWhaleFuncInfo *info,
                                    unsigned index, char **source, int *guard_pc);

/* Offline code is trusted and lives at least as long as the compiled tree.
   This visitor includes the script or module entry before its children. */
typedef int (*JSWhaleConservativeFn)(void *frame);
typedef int (*JSWhaleAOTVisitor)(void *, JSContext *, const JSWhaleFuncInfo *,
                                uint32_t, JSWhaleNumericFn *, JSWhaleConservativeFn *,
                                unsigned *self_guard);
JS_EXTERN int JS_WhaleVisitAOTFunctions(JSContext *ctx, JSValueConst compiled,
                                        JSWhaleAOTVisitor visit, void *opaque);
JS_EXTERN int JS_WhaleRenderConservative(JSContext *ctx, const JSWhaleFuncInfo *info,
                                        unsigned index, FILE *out);

/* Number of JSValue slots the engine lends to a JIT-compiled function so it has
   somewhere GC can see an object it is holding across a helper call.

   This is not an optimisation, it is what makes objects possible in JIT code at
   all. The generated function is a plain C function: it has no JSStackFrame, GC
   does not scan the C stack, and so a `void *` in a C local is invisible to the
   collector - the object would be freed underneath it. The engine therefore
   reserves this many slots immediately after the JS operand stack, walks them
   as part of the frame, and hands the address to the JIT. The JIT puts object
   number k in slot k.

   Borrowing them costs nothing at run time: the JIT keeps every intermediate
   value in C doubles and never uses the JS operand stack, which is the region
   these slots sit right behind. */
#define WHALE_OBJ_SLOTS 44
/* The slots from WHALE_CALL_BASE up are the scratch a compiled call needs: the
   arguments have to sit in JSValues the collector can see for as long as the
   callee runs, and slots are the only such place the generated code has. Object
   literals and arrays take slots from 0, so they must stay below the base - the
   generator refuses a function that allocates past it.
 
   This used to be 20, which was wrong: everything below the base is named
   through a type word, and the word used to be one byte which could only carry
   15 slots (see WHALE_OBJ_MAX). The base is now exactly that limit, so "below
   the base" and "encodable" are the same set. The call scratch above it is
   spelled as plain integer literals in the generated code and is unaffected.

   The frame grew from 28 to 44 slots when the base went from 15 to 31: 44 is
   31 encodable slots plus the same 13-slot call scratch. Each slot is a
   JSValue, so the frame block goes from 448 to 704 bytes - paid per call, and
   zeroed and released per call. That is why the base stops at 31 and not 63:
   63 also clears the three slot-pool bails but measured objshape 228ms against
   137ms, because every compiled frame reserves the slots whether it uses them
   or not. */
#define WHALE_CALL_BASE 31
#define WHALE_CALL_SLOTS (WHALE_OBJ_SLOTS - WHALE_CALL_BASE)

/* The highest object slot a *type word* can name.
 *
 * WHALE_OBJ_T/VAL_T/ARR_T/STRUCT_T put the slot in the bits above the low
 * nibble as slot+1 and the type in the low nibble, because cur[] is an array
 * that is snapshotted at every jump target - a parallel slot array would need
 * its own snapshot handling. The word used to be one byte, leaving 4 bits for
 * the slot: 0..14, and slot 15 encoded as 0x08 which decoded back as slot -1.
 * It is 16 bits now (whale_ty_t), so the payload is 12 bits and this limit is
 * the frame budget rather than the encoding.
 *
 * A wrong slot number here is a read of somebody else's slot: a silent wrong
 * answer whose symptom moves with the memory layout, which is what WhaleNode
 * hit in esrap (a `node.type` read returning a number, so `.includes` threw
 * "not a function"). */
#define WHALE_OBJ_MAX 31
/* The two numbers are one invariant, so state it once: every slot that is
   written into a type byte is allocated below WHALE_CALL_BASE, and every slot
   below WHALE_CALL_BASE must be encodable. If either constant is ever raised
   on its own, this stops the build instead of turning into a wrong answer. */
#if WHALE_CALL_BASE > WHALE_OBJ_MAX
#error "WHALE_CALL_BASE exceeds WHALE_OBJ_MAX: those slots cannot be encoded in a type byte"
#endif
/* object-property inline-cache pairs the generated code can declare */
#define WHALE_FIELD_CACHE 24

/* The closure-slot index space the generator tracks: get_var_ref/put_var_ref
   indices, bounded by the function's closure_var_count. Lives here because the
   engine's var_ref helpers (JS_WhaleVarRefGetNum and friends) bound `idx` by
   the same number - they used to hardcode 4, which refused every closure wider
   than four captured names once the generator's own tables were raised past it. */
#define WHALE_VR_MAX 64

/* Locals the generator tracks. Every per-local table in whale_jit.c is this
   wide, so a function past it is refused at the entry gate rather than writing
   past the end of a static.

   256 rather than 64: a minified bundle's outer function routinely has more
   than 64 locals (the stress set's locals128.js has 130), and the tables are
   small enough that quadrupling them costs nothing measurable - the widest is
   whale_obj_atoms[SLOTS][WHALE_ATOM_MAX], 32 KiB at this size. */
#define WHALE_JIT_MAX_SLOTS 256

/* Operand-stack depth, a separate ceiling from the local count.

   It cannot follow WHALE_JIT_MAX_SLOTS: `cur[state_len - 1]` carries the depth
   in one byte of the snapshot, so stack_size + WHALE_INLINE_EXTRA has to stay
   under 256 and there is no room to double again. A function with 130 locals
   and a 20-deep stack is the common shape; one shared constant refused it on
   the local count alone. */
#define WHALE_JIT_MAX_STACK 128

/* Unboxed struct slots. A slot whose observed shape set is settled holds its fields
   as plain doubles in the frame instead of a heap object with a shape: one load per
   field, no shape check, no tag branch, no pointer chase. The layout is the UNION of
   the observed shapes, and a field that is not present in every one of them keeps its
   slot plus a presence flag - reserving eight bytes each is cheap next to the access
   it replaces, which is the whole argument for doing this at all.

   Flat arrays rather than a generated struct type: indexing a fixed base by a
   compile-time constant is the same single load, and it keeps the frame declaration
   from having to be built dynamically. */
#define WHALE_STRUCT_SLOTS  4
/* Free-list buckets only now, not a layout cap: reusing an object wider than
   this saves little (wide objects are rare), so those free normally. Layouts
   go up to WHALE_ATOM_MAX; static columns are cheap, and cutting them would
   just push fields back to the map. */
#define WHALE_STRUCT_FIELDS 16

/* The unset marker for an unboxed field, and the shape of the initialisation.

   A field is two words: value first, tag second (measured - sizeof(JSValue) is 16
   and JS_UNDEFINED is value 0, tag 3). A fresh field must read as undefined and
   must NOT look like a member of the object, and the two states differ only in
   what those words hold:

       never assigned   value = WHALE_STR_UNSET_VALUE, tag = WHALE_STR_UNSET_TAG
       assigned undefined   value = 0, tag = JS_TAG_UNDEFINED
       assigned a number    value = <bits>, tag = JS_TAG_FLOAT64

   The marker is written as a macro rather than a literal at the point of use, so
   the value is stated once and the initialisation loop stays a plain loop. */
#define WHALE_STR_UNSET_TAG   JS_TAG_UNDEFINED
#define WHALE_STR_UNSET_VALUE ((int64_t)JS_TAG_UNDEFINED)
/* property names the generator can reason about (object literals only) */
#define WHALE_ATOM_MAX 32
/* direct calls the generator records, to see which loops contain one */
#define WHALE_CALL_MAX 32

/* nested `catch` blocks the generator tracks, innermost last. Bounded like the
   others: past it, `catch` makes the function give up rather than mis-track. */
#define WHALE_CATCH_MAX 16

/* `gosub` sites the generator lowers. A finally block is entered through a
   gosub from every path that has to run it, and each site needs its own return
   point, so the table is sized for a handful of finally blocks per function.
   Past it the function gives up rather than mis-track. */
#define WHALE_GS_MAX 16

/* Compile one function. Returns 1 and fills entry_out/handle_out on success;
   the caller owns both, and releases the handle with JS_WhaleJitRelease(). */
int  JS_WhaleJitCompileFunction(JSContext *ctx, const JSWhaleFuncInfo *info,
                                void **entry_out, void **handle_out);
void JS_WhaleJitRelease(void *handle);

/* Mark the compile(s) that follow as speculative: they may legitimately find
   nothing to compile, and a failure must not be reported as a JIT defect.

   quickjs.c compiles some functions more than once to cover a reading the
   bytecode alone cannot decide - the two meanings of a closure-slot call
   (self-recursion vs. a captured helper), and the generic no-assumption
   fallback. The summary that exists to catch *silent fallbacks* was counting
   those attempts: `fib` reported "3 compilation(s) failed" while its JIT
   entry was installed and running. */
void JS_WhaleJitSpeculative(int on);
/* Withdraw the most recent recorded failure: the function compiled on a later
   attempt, so that one was the wrong reading of a closure-slot call and not a
   fallback to the interpreter. */
void JS_WhaleJitFailUndo(void);

/* The numeric-leaf entry of the function compiled by the most recent
   JS_WhaleJitCompileFunction call, or NULL.

   A function whose arguments and result are all numbers, that parks no object,
   never calls and has no closure state, is also emitted under a frame-free ABI:

       double f(void *ctx, double *args, int *deopt);

   No JSValue, no boxing, no JSStackFrame - so a compiled caller can invoke it
   the way it invokes its own core, and an interpreted call site only pays one
   unbox per argument. Anything the ABI cannot express sets *deopt and the
   caller falls back to the ordinary entry. */
void *JS_WhaleJitLastNatEntry(void);

/* services the engine provides to the generator */
JS_EXTERN int JS_WhaleVarRefIsSelf(JSContext *ctx, void **var_refs, int idx, JSValue self);
/* Fill `out` with the bytecode of the function literal in cpool[idx], so the
   generator can look inside a callee that was declared in the same body. Returns
   0 when that pool entry is not a function. */
int JS_WhaleCpoolFuncInfo(JSContext *ctx, const JSValue *cpool, int idx,
                          JSWhaleFuncInfo *out);
/* Closure slot read/write as a number. 0 to deopt: no binding, or a value that
   is not a number. This is what lets a function that captures an enclosing
   variable stay in the JIT instead of falling back to the interpreter. */
JS_EXTERN int JS_WhaleVarRefGetNum(JSContext *ctx, void *var_refs, int idx, double *out);
JS_EXTERN int JS_WhaleVarRefSetNum(JSContext *ctx, void *var_refs, int idx, double v);
/* Store the value parked in object slot `slot` into closure slot idx. This is
   the generic counterpart that `set_var_ref` needs: it keeps the value on the
   stack, and a function stored with `var c = makeCounter()` has to travel as
   the JSValue it is. */
JS_EXTERN int JS_WhaleVarRefSetVal(JSContext *ctx, void *var_refs, int idx, int slot);
/* Is closure slot idx initialised? Returns 1 when it is (or when there is no
   such cell), 0 after raising the ReferenceError the interpreter's
   OP_get_var_ref_check would - a captured `let`/`const` read before its
   declaration. That opcode was the most common bail in the second WhaleNode
   report (44 of 157) because the parser emits it for every captured binding. */
JS_EXTERN int JS_WhaleVarRefCheck(JSContext *ctx, void *var_refs, int idx);
/* `typeof` of a value the generator already typed: parks the resulting string
   in out_slot. kind 0=number 1=boolean 2=function 3=object. */
JS_EXTERN int JS_WhaleTypeofKind(JSContext *ctx, int kind, int out_slot);
/* `typeof` of a parked value: parks the result string in object slot `slot`
   and answers 1, or 0 to deopt. A parked value is the only operand whose type
   is not a compile-time fact - every other kind the generator holds has a
   known typeof, so those fold without a call. */
JS_EXTERN int JS_WhaleTypeofValue(JSContext *ctx, int val_slot, int out_slot);
/* The prologue initialisations the parser emits as OP_special_object:
   `this.active_func`, the home object, `arguments`, the var object. Parks the
   answer in `out_slot`. 0 = this variant needs a JS_CallInternal local the JIT
   frame does not carry (new.target), so the caller refuses at compile time
   rather than deopting on every call. */
JS_EXTERN int JS_WhaleSpecialObject(JSContext *ctx, int arg, int out_slot);
/* The OP_special_object argument for `new.target`. It lives in quickjs.c's own
   enum, and the generator has to name it to know which variant to refuse at
   compile time rather than deopt on - so the engine hands over the number
   instead of a second copy of the enum drifting out of step. */
JS_EXTERN int JS_WhaleSpecialObjectNewTarget(void);
/* `check_ctor`: 1 when this frame was entered as a constructor, 0 after raising
   the TypeError the interpreter raises. Pops and pushes nothing. */
JS_EXTERN int JS_WhaleCheckCtor(JSContext *ctx);
/* `this`, with the interpreter's sloppy/strict rules, parked in `out_slot`.
   The receiver is neither an argument nor a local: the parser emits push_this
   in the prologue precisely to create the local, so it has to come from the
   frame. */
JS_EXTERN int JS_WhalePushThis(JSContext *ctx, int out_slot);
/* Write parameter `idx` to the frame's argument slot, for a function that also
   builds an `arguments` object (which aliases arg_buf). A numeric value and a
   parked one, because either can be stored. */
JS_EXTERN int JS_WhaleArgSetNum(JSContext *ctx, int idx, double v);
JS_EXTERN int JS_WhaleArgSetVal(JSContext *ctx, int idx, int val_slot);
/* Is the value parked in `slot` nil? mode 0 = null or undefined, 1 = undefined,
   2 = null. The generator's operand types fold this away; only an opaque
   parked value has to be asked. */
JS_EXTERN int JS_WhaleObjSlotIsNil(JSContext *ctx, int slot, int mode);
/* Compare two parked values (`===`, `==`, `<`, ...) and answer 0/1 in the double
   domain. The generator's operand slots are the two sources; only one scratch
   slot is needed, where JS_WhaleBinopVal needs three - and a comparison has no
   result value to park at all. 0 = exception or unsupported operator, so the
   caller deopts. */
JS_EXTERN int JS_WhaleCmpValNum(JSContext *ctx, int op, int a_slot, int b_slot, double *out);
/* A bitwise op (`& | ^`) whose operands are parked values, answered as a number
   in the double domain. The result is int32 by definition, so it needs no
   result slot - returning one would make the loop-carried local a VAL and the
   back edge would conflict with the entry edge's NUM. */
JS_EXTERN int JS_WhaleBitopVal(JSContext *ctx, int op, int a_slot, int b_slot, double *out);
/* Park whatever closure slot idx holds in object slot `slot`, whatever kind of
   value it is. Used when the slot feeds a call: the value is either this
   function (self-recursion) or an enclosing closure's function. */
JS_EXTERN int JS_WhaleVarRefGetObj(JSContext *ctx, void *var_refs, int idx, int slot);
JS_EXTERN int JS_WhaleCheckStack(JSContext *ctx);
JS_EXTERN void JS_WhaleDeoptNote(JSContext *ctx, int flag);   /* WHALE_DEOPT_DBG: did this call really run compiled? */
JS_EXTERN void JS_WhaleDeoptWhy(JSContext *ctx, int code);    /* deopt census: 0=guard 1=shape 2=tag */
/* Diagnostic: a generated core reports the value it is about to return. */
JS_EXTERN void JS_WhaleCoreRet(JSContext *ctx, int tag, double v);
int JS_WhaleOpSize(int op);   /* bytecode operand size, from the interpreter table */

/* ---- mixed compilation: the single-instruction fallback ----

   An instruction the generator cannot lower is handed to the engine instead of
   throwing the whole function away. The values it works on travel through the
   frame's own operand stack - the memory the interpreter uses - so only the
   values this one instruction touches are converted, not the whole frame.

   Protocol for one instruction: push its n_pop inputs into operand slots
   0..n_pop-1, run it, then read the n_push results back from slots 0..n_push-1.
   Every call may return 0, and 0 always means "assume nothing" - the generator
   then deoptimises the call. Control flow (goto, return, call, throw) is NOT
   covered and must never be handed over: the generated code is structured and
   cannot follow a branch it did not emit itself. */

/* is this opcode one the fallback can run? ask before emitting, so a function
   never compiles only to deopt at run time (which loses the entry for good) */
int JS_WhaleStepCovers(int op);
/* how many values an opcode pops / pushes; -1 when op is not an opcode */
void JS_WhaleOpArity(int op, int *n_pop, int *n_push);
/* The same for the instruction at `pos` in `pc[0..len)`: the variable part of
   an `npop` opcode (call_method's arguments, array_from's element count, eval's
   argc) is included, which the table-driven form above cannot know. Any walk
   that tracks stack depth has to use this one - the fixed n_pop is short by
   argc at every method call, and the drift is what typed a closure slot callee
   as a number (bail 15856). */
void JS_WhaleOpArityAt(const uint8_t *pc, int len, int pos,
                       int *n_pop, int *n_push);
/* put generator-side value i on the operand stack: a number, or a parked object */
JS_EXTERN int JS_WhaleStepPushNum(JSContext *ctx, int i, double v);
JS_EXTERN int JS_WhaleStepPushSlot(JSContext *ctx, int i, int slot);
/* run the instruction at bytecode offset pc_off; 0 = engine threw or not covered */
JS_EXTERN int JS_WhaleStepRun(JSContext *ctx, int pc_off, int n_pop, int n_push);
/* read result i back: whether it is a number, its number, or park it in a slot */
JS_EXTERN int JS_WhaleStepOutIsNum(JSContext *ctx, int i);
JS_EXTERN double JS_WhaleStepOutNum(JSContext *ctx, int i);
JS_EXTERN int JS_WhaleStepOutSlot(JSContext *ctx, int i, int slot);
/* Result i as a boolean: whether it is one, and its 0/1 value. A stepped
   instruction whose result is a boolean (is_null and friends) does not need an
   object slot for it. */
JS_EXTERN int JS_WhaleStepOutIsBool(JSContext *ctx, int i);
JS_EXTERN int JS_WhaleStepOutBool(JSContext *ctx, int i);
/* release the first n operand slots - they are only this instruction's stage */
JS_EXTERN void JS_WhaleStepClear(JSContext *ctx, int n);

/* Object slots: the GC-visible place for the JIT to keep an object across a
   helper call (see WHALE_OBJ_SLOTS above). The engine implements these against
   the calling frame, so the generated code does not have to pass an address. */
/* Every helper the generated code calls has to be exported: the JIT resolves it
   by name at link time, and in the DLL build that means a real export, not just
   a definition. Without JS_EXTERN these were visible inside the DLL and absent
   from its import table, which surfaced as
   "undefined symbol 'IAT.JS_WhaleObjSlotAtom'". */
JS_EXTERN void JS_WhaleObjSlot(JSContext *ctx, int k, JSValue v);   /* park object in slot k */
/* Park a null, or the value of an atom, in an object slot. Pushing a non-number used
   to abandon the whole function; these are the two instructions that do it most. */
JS_EXTERN void JS_WhaleObjSlotNull(JSContext *ctx, int k);
JS_EXTERN void JS_WhaleObjSlotEmptyString(JSContext *ctx, int k);
JS_EXTERN void JS_WhaleObjSlotUndef(JSContext *ctx, int k);
JS_EXTERN int  JS_WhaleObjSlotAtom(JSContext *ctx, int atom, int k);
/* Apply a real JS binary operator to two parked values (see quickjs.c). Returns 0 on
   exception, in which case the generated code must deopt. */
JS_EXTERN int JS_WhaleBinopVal(JSContext *ctx, int op, int a_slot, int b_slot,
                               int out_slot);
/* The same, with one side a plain double instead of a parked value. `num_is_a`
   says which side the double is. Saves the slot that boxing the number would
   otherwise take - the wall a function with ten parked values runs into. */
JS_EXTERN int JS_WhaleBinopValNum(JSContext *ctx, int op, int a_slot, double num,
                                  int num_is_a, int out_slot);
/* The same, answering as a double instead of parking the result. For a compound
   store into a numeric local (`s += v` in a for-of loop): storing the sum back
   as a parked value would turn `s` from NUM into VAL and the loop head's
   snapshot - NUM - then conflicts on the back edge. 0 means deopt: the result
   is not a number, or the operation threw. */
JS_EXTERN int JS_WhaleBinopValNumD(JSContext *ctx, int op, int a_slot, double num,
                                   int num_is_a, double *out);
/* `"literal" + small int` with a bounded result cache, for the render-loop shape
   `"c" + (i % 3)`. `atom` is the left operand's atom (the generator emitted the
   push, so it knows it). Returns 0 when the operands are not that shape; the
   caller then uses JS_WhaleBinopVal. The result is parked in out_slot. */
JS_EXTERN int JS_WhaleConcatAtomInt(JSContext *ctx, int atom, int b_slot,
                                    int out_slot);
JS_EXTERN void JS_WhaleConcatCacheFree(JSRuntime *rt);
/* `obj[field] = prefix_atom + v` in one call: the render loop's
   `{ cls: "c" + (i % 3) }`. Returns 0 when v is not a small integer; the caller
   then emits the general sequence. `str_slot` is scratch. */
JS_EXTERN int JS_WhaleObjDefineConcat(JSContext *ctx, int obj_slot,
                                      int field_atom, int prefix_atom,
                                      int str_slot, double v);
/* Build a whole object literal in one call. `atoms[k]` names field k;
   `num_mask` bit k selects `nums[k]` (a double) over `slots[k]` (a JSValue).
   `bool_mask` bit k marks a numeric field whose value is a comparison result:
   the generator's double domain carries it as 0/1 and it has to be boxed as a
   JS boolean, not the number. Returns 0 to deopt. The field set is a
   compile-time constant, so the caller fills the arrays once per call site
   rather than per iteration. */
JS_EXTERN int JS_WhaleObjBuild(JSContext *ctx, int slot, const int *atoms, int n,
                               const double *nums, const int *slots,
                               unsigned num_mask, unsigned val_mask,
                               unsigned bool_mask);
/* Build a numeric literal and store it into an array element in one call:
   `a[i] = { x: <num>, ... }`. Every field must be numeric. */
JS_EXTERN int JS_WhaleObjBuildStore(JSContext *ctx, int arr_slot, double idx,
                                    int obj_slot, const int *atoms, int n,
                                    const double *nums, unsigned num_mask,
                                    unsigned bool_mask);
/* `obj[field] = null` / `obj[field] = "literal"`: the value is a compile-time
   constant, so one call does both the value materialisation and the define.
   The general path needs two (park the value, then define from the slot). */
JS_EXTERN int JS_WhaleObjDefineNull(JSContext *ctx, int obj_slot, int field_atom);
JS_EXTERN int JS_WhaleObjDefineAtom(JSContext *ctx, int obj_slot, int field_atom,
                                    int val_atom);

/* Read property `atom` of the object in `slot` as a JSValue and park it in
   `out_slot`, using the caller's (shape, pointer) cache pair. 0 means deopt -
   not an object, no such property, or an accessor. This is the nested-record
   arm: `v.props` is an object, so the numeric read above can only refuse it. */
JS_EXTERN int JS_WhaleObjFieldVal(JSContext *ctx, int slot, int atom,
                        void **shape_cache, void **ptr_cache, int out_slot,
                        int *deopt);

/* Exception handling. The handler targets live in the generator (the bytecode says
   where a `catch` goes); the runtime raises and answers whether something was
   raised. A generated function tests JS_WhaleStepFailed only after a helper that
   can raise - never after plain arithmetic, a comparison or a local access. */
JS_EXTERN int JS_WhaleStepFailed(JSContext *ctx);
JS_EXTERN int JS_WhaleThrow(JSContext *ctx, JSValue v);
JS_EXTERN JSValue JS_WhaleTakeException(JSContext *ctx);
/* Move a callable from the constant pool into an object slot, so the general call
   path can use a callee that inlining could not expand. */
JS_EXTERN int JS_WhaleCpoolSlot(JSContext *ctx, int idx, int k);
/* Make the closure `cpool[idx]` closes over this frame and park it in slot k.
   A closure is a real object with captured-variable cells, so unlike a
   declaration it cannot be represented by its pool entry. */
JS_EXTERN int JS_WhaleCpoolClosure(JSContext *ctx, int idx, int k);
/* Give the value in slot k the name `atom` (OP_set_name). */
JS_EXTERN int JS_WhaleObjSetName(JSContext *ctx, int slot, int atom);
/* Park any constant-pool entry in slot k, whatever its tag. push_const8 with a
   function bytecode entry is how a class definition starts, and that entry is
   not a callable JS object - JS_WhaleCpoolSlot refuses it. */
JS_EXTERN int JS_WhaleCpoolValue(JSContext *ctx, int idx, int k);
/* OP_define_class: [parent, ctor_bfunc] -> [ctor, proto]. */
JS_EXTERN int JS_WhaleDefineClass(JSContext *ctx, int parent_slot, int bfunc_slot,
                                  int atom, int class_flags,
                                  int ctor_slot, int proto_slot);
/* OP_define_method: [obj, value] -> [obj]. */
JS_EXTERN int JS_WhaleDefineMethod(JSContext *ctx, int obj_slot, int val_slot,
                                   int atom, int op_flags);
/* OP_set_home_object: the method is func_slot, its home object is home_slot. */
JS_EXTERN int JS_WhaleSetHomeObject(JSContext *ctx, int home_slot, int func_slot);
/* OP_close_loc: close_lexical_var(ctx, b, sf, idx). */
JS_EXTERN void JS_WhaleCloseLoc(JSContext *ctx, int idx);
JS_EXTERN int JS_WhaleObjToBool(JSContext *ctx, int slot);
JS_EXTERN JSValue JS_WhaleObjGet(JSContext *ctx, int k);            /* read it back */
/* Park a plain number in slot k, so it can be a call argument (JS_Call takes
   JSValues, and an argument has to stay visible to GC while the callee runs). */
JS_EXTERN int JS_WhaleObjSlotNum(JSContext *ctx, int slot, double v);
/* Read the value in slot k as a number, or set *deopt and answer 0 when it is
   not one. The read half of JS_WhaleObjSlotNum, used by the loop head guard
   that puts a back edge's parked value back into the double the entry edge
   typed the head with. */
JS_EXTERN double JS_WhaleSlotNum(JSContext *ctx, int slot, int *deopt);
/* Park a boolean in slot k. The generator holds booleans as 0/1 in its double
   domain; boxing one with JS_WhaleObjSlotNum made `'eq=' + (a === b)` answer
   `eq=0`, because the value is a boolean to JS and not a number. */
JS_EXTERN int JS_WhaleObjSlotBool(JSContext *ctx, int slot, int b);
/* Call the value in func_slot with the arguments parked in
   arg_base..arg_base+argc-1. The result is parked in ret_slot, or dropped when
   ret_slot is negative. 0 means deopt (the call threw). Callee and arguments are
   borrowed from their slots, which is what keeps them alive across the call. */
JS_EXTERN int JS_WhaleCallValue(JSContext *ctx, int func_slot, int argc, int arg_base,
                      int ret_slot);
/* Speculative inline support: resolve closure slot `idx` to the bytecode
   function it currently holds (filling `out` the way whale_on_call does, and
   handing back the function object pointer), and the runtime guard that checks
   the slot still holds the function a call site was compiled against. The
   expected pointer is registered compile-time (JS_WhaleVrExpectAdd) and only
   its table index travels in the generated code. */
int JS_WhaleVarRefFuncInfo(JSContext *ctx, int idx,
                           void **fn_out, JSWhaleFuncInfo *out);
int JS_WhaleVrExpectAdd(JSContext *ctx, void *fn);
JS_EXTERN int JS_WhaleVarRefIsFn(JSContext *ctx, void *var_refs, int idx, int expect_slot);
/* The storage cell of closure slot `idx`: get_var_ref/put_var_ref become
   tag-checked loads and stores through it (zero helper calls per access). */
JS_EXTERN JSValue *JS_WhaleVarRefPval(JSContext *ctx, void *var_refs, int idx);
/* OP_call_method: the callee is a property of a receiver. Receiver and method
   travel in their own slots, the receiver becoming `this`; everything else is
   JS_WhaleCallValue. 0 means the call threw - the exception is pending and the
   callee must not run again. */
JS_EXTERN int JS_WhaleCallMethodValue(JSContext *ctx, int func_slot, int this_slot,
                            int argc, int arg_base, int ret_slot);
/* `new F(...)`: the same slot arrangement as JS_WhaleCallValue, but through the
   constructor path, so the result is a new object and the callee is its own
   new.target. One call out is the whole cost - `new` does the prototype dance. */
JS_EXTERN int JS_WhaleConstructValue(JSContext *ctx, int func_slot, int argc, int arg_base,
                           int ret_slot);
/* The same call, to this function itself, for arguments the double domain cannot
   carry: the self-recursion path packs its arguments into a double array, so a
   self-call that passes a parked object has to come through here instead. The
   function itself comes from the running frame - see the definition. */
JS_EXTERN int JS_WhaleCallSelfValue(JSContext *ctx, int argc, int arg_base, int ret_slot);
/* `new F(...)` where F is the running function itself - WHALE_T_SELF is not a
   slot, so the general constructor path cannot look it up. */
JS_EXTERN int JS_WhaleConstructSelfValue(JSContext *ctx, int argc, int arg_base, int ret_slot);
/* Duplicate slot src into slot dst (moving an already-parked value into the
   contiguous scratch area a call needs). */
JS_EXTERN int JS_WhaleObjSlotCopy(JSContext *ctx, int src, int dst);
/* Park argument `v` in slot k when it is an object, so a parameter used as the
   receiver of a property access can travel as the JSValue it is. 0 means "not an
   object" and deopts. */
JS_EXTERN int JS_WhaleArgGetObj(JSContext *ctx, JSValue v, int slot);
/* Park argument `v` in slot k whatever its tag. A parameter that is stored into
   an object field as its value (`{ props: props }`) may be an object, a string
   or null, so no tag assumption is legal there. */
JS_EXTERN int JS_WhaleArgGetVal(JSContext *ctx, JSValue v, int slot);
/* The pending exception as a value the generated code can return. */
JS_EXTERN JSValue JS_WhaleExceptionValue(JSContext *ctx);

/* Typed-array support. The generated code has no JSValue domain, so an array
   travels as an object slot number - a compile-time constant - and these do the
   object work. Each returns 0 to mean "deopt", and none may raise. */
JS_EXTERN int JS_WhaleGetGlobalObj(JSContext *ctx, int atom, int slot);
JS_EXTERN int JS_WhaleNewU8Array(JSContext *ctx, int ctor_slot, double n, int out_slot);
JS_EXTERN int JS_WhaleTAU8Get(JSContext *ctx, int slot, double idx, double *out);
JS_EXTERN int JS_WhaleTAU8Set(JSContext *ctx, int slot, double idx, double v);

/* Buffer base + element count for a Uint8Array in `slot`, so generated code can
   fetch both once and then index directly instead of calling an accessor per
   element. NULL means deopt. */
JS_EXTERN uint8_t *JS_WhaleTAU8Ptr(JSContext *ctx, int slot, double *len_out);

/* Nonzero-byte count over [lo, hi] (inclusive) of the Uint8Array in `slot`,
   for whole-loop `if (arr[g]) acc++` reduction. Negative means deopt. */
JS_EXTERN double JS_WhaleTAU8CountNZ(JSContext *ctx, int slot, double lo, double hi);

/* Plain-object fields, for the JIT's object-literal path. `JS_WhaleObjShape`
   gives an opaque key the generated code caches; `JS_WhaleObjFieldPtr` resolves
   a property against it and returns the address of its value, or NULL to deopt
   (wrong shape, missing property, or an accessor). */
JS_EXTERN int JS_WhaleObjNew(JSContext *ctx, int slot);
JS_EXTERN void *JS_WhaleObjShape(JSContext *ctx, int slot);
JS_EXTERN JSValue *JS_WhaleObjFieldPtr(JSContext *ctx, int slot, int atom, void **shape_io);
/* Define a numeric property, for an object literal's initialisers. */
JS_EXTERN int JS_WhaleObjDefineNum(JSContext *ctx, int slot, int atom, double v);
/* The boolean twin: the generator's double domain carries a boolean as 0/1, so
   a field defined from a comparison has to be boxed as a JS boolean. */
JS_EXTERN int JS_WhaleObjDefineBool(JSContext *ctx, int slot, int atom, int b);
/* Define a property from a parked value instead of a double. */
JS_EXTERN int JS_WhaleObjDefineValue(JSContext *ctx, int slot, int atom, int val_slot);

/* The cold branch of an inlined property read: sets *deopt and returns 0 when
   the value is neither an int32 nor a float64. */
JS_EXTERN double JS_WhaleObjValueNum(JSContext *ctx, JSValue *v, int *deopt);
/* Packed-array access: the backing store plus element count (NULL to deopt), a
   fresh empty array, and a numeric element store that appends. */
JS_EXTERN JSValue *JS_WhaleArrPtr(JSContext *ctx, int slot, double *len_out);
JS_EXTERN int JS_WhaleArrNew(JSContext *ctx, int slot);
JS_EXTERN int JS_WhaleArrSetNum(JSContext *ctx, int slot, double idx, double v);
JS_EXTERN int JS_WhaleArrSetBool(JSContext *ctx, int slot, double idx, int b);
/* The same store, with the value parked in another slot - `out[i] = t` where t
   is an object or any opaque value. */
JS_EXTERN int JS_WhaleArrSetVal(JSContext *ctx, int slot, double idx, int val_slot);
/* Park argument `idx` in object slot `slot` as a packed array; 0 to deopt. Lets
   a function that takes an array stay in the JIT - the generated code assumes
   the parameter is one (a wrong guess only bails) and this checks it. */
JS_EXTERN int JS_WhaleArrBind(JSContext *ctx, int slot, JSValue *args, int idx);
/* `arr[idx]` with the container left on the stack (`get_array_el2`). The element
   is parked in `out_slot` as an opaque value - it may be an object, a string or
   a hole, none of which fit a double. 0 to deopt. */
JS_EXTERN int JS_WhaleArrGetVal(JSContext *ctx, int slot, double idx, int out_slot);

/* Numeric property access with a shape cache held in the caller: *shape_cache
   and *ptr_cache are two opaque words the generated code declares. Sets *deopt
   and returns 0 when the shape changed under it, the property is missing, or
   the value is neither an int32 nor a float64. */
JS_EXTERN double JS_WhaleObjFieldNum(JSContext *ctx, int slot, int atom,
                           void **shape_cache, void **ptr_cache, int *deopt);
JS_EXTERN int JS_WhaleObjStoreValue(JSContext *ctx, int slot, int atom, int val_slot,
                                    void **shape_cache, void **ptr_cache);
JS_EXTERN int JS_WhaleObjStoreNum(JSContext *ctx, int slot, int atom, double v,
                        void **shape_cache, void **ptr_cache);
JS_EXTERN int JS_WhaleObjStoreBool(JSContext *ctx, int slot, int atom, int b,
                        void **shape_cache, void **ptr_cache);

/* The native form of an object - a second view of the same thing, which travels with
   the object instead of being rebuilt at every boundary. See the definitions in
   quickjs.c for the design, and notes/whale-step-repro.md for what it replaces.

   The ...Slot forms take an object slot, which is how generated code holds an object.
   Field/Put are what the field paths use when a native form is present; they refuse
   (deopt) when it is absent or the shape has moved on, and the caller falls back. */
JS_EXTERN int JS_WhaleNativeEnsureSlot(JSContext *ctx, int slot, const int *atoms, int n);
JS_EXTERN double JS_WhaleNativeSlotFieldNum(JSContext *ctx, int slot, int col, int *deopt);
JS_EXTERN int JS_WhaleNativeSlotPutNum(JSContext *ctx, int slot, int col, int atom, double v);

/* The C-struct object: a new kind of object whose property values live in flat columns
   reached by a compile-time offset. The generated code calls these by slot, the way it
   holds any object. New builds one and fills `slot`; the other two read and write one
   column. See notes/whale-struct-object.md. */
JS_EXTERN int JS_WhaleStructNew(JSContext *ctx, const int *atoms, int nslots, int slot);
JS_EXTERN int JS_WhaleStructFieldNum(JSContext *ctx, int slot, JSAtom atom, double *out);
JS_EXTERN int JS_WhaleStructSetNum(JSContext *ctx, int slot, JSAtom atom, double v);
JS_EXTERN int JS_WhaleStructSetBool(JSContext *ctx, int slot, JSAtom atom, int b);
/* The struct's flat column array (see JS_WhaleStructNew). Valid for the
   struct's lifetime; a factory writes its columns through it directly. */
JS_EXTERN JSValue *JS_WhaleStructDataPtr(JSContext *ctx, int slot, double *len_out);

/* Compile-time only - never called by generated code. Does global `atom` name
   the Uint8Array constructor? Asking while emitting is what keeps each stack
   slot's held type a single compile-time fact. */
int JS_WhaleGlobalIsU8Ctor(JSContext *ctx, int atom);

/* Test hook: force a GC, then report the .length of whatever is in slot k, or -1
   if the slot does not hold an object. It exists to prove the slots survive a
   collection, which is otherwise unobservable from JS. */
JS_EXTERN int JS_WhaleObjProbe(JSContext *ctx, int k);

/* Park a copy of v in slot 0, collect, then report its .length (-1 if v is not an
   object). Combined into one call so generated code never has to reference
   js_dup, which is static to the engine. */
JS_EXTERN int JS_WhaleObjProbeFrom(JSContext *ctx, JSValue v);

/* Keyword ids for the token emitters. The generator names a keyword; the
   TinyCC-side file maps it to its own TOK_*. ORDER MUST MATCH kwtok[] in
   src/tcc/whale_tcc_iface.c. */
enum {
    JS_WK_INT = 0, JS_WK_CHAR, JS_WK_VOID, JS_WK_LONG, JS_WK_UNSIGNED, JS_WK_FLOAT,
    JS_WK_DOUBLE, JS_WK_STATIC, JS_WK_EXTERN, JS_WK_TYPEDEF, JS_WK_STRUCT,
    JS_WK_RETURN, JS_WK_IF, JS_WK_ELSE, JS_WK_WHILE, JS_WK_FOR, JS_WK_DO,
    JS_WK_BREAK, JS_WK_CONTINUE, JS_WK_GOTO, JS_WK_SWITCH, JS_WK_CASE,
    JS_WK_DEFAULT, JS_WK_SIZEOF, JS_WK_REGISTER, JS_WK_UNION, JS_WK_ENUM, JS_WK_SHORT,
};

/* operator ids for JS_WhaleTokOp (same idea as the keyword ids) */
enum {
    JS_OP_ADD = 0, JS_OP_SUB, JS_OP_MUL, JS_OP_DIV,
    JS_OP_LT, JS_OP_LE, JS_OP_GT, JS_OP_GE, JS_OP_EQ, JS_OP_NE,
    JS_OP_OR, JS_OP_AND,
    /* These are single tokens in C, not two characters: the parser never sees
       a lexer, so `wt('<'); wt('<')` would arrive as two `<` and fail with
       "')' expected (got \"<\")". */
    JS_OP_SHL, JS_OP_SAR, JS_OP_SHR,
    /* member access, for inlined property reads: -> is one token in C */
    JS_OP_ARROW, JS_OP_DOT,
};

/* provided by src/tcc/whale_tcc_iface.c */
void JS_WhaleTokKw(int w);
void JS_WhaleTokIdent2(const char *name);
void JS_WhaleTokSlot(const char *prefix, int n);
void JS_WhaleTokInt(int v);
void JS_WhaleTokDouble(double v);
void JS_WhaleTokChar(int ch);
void JS_WhaleTokOp(int o);
/* is this token the keyword `w` (a JS_WK_* id)? for rewriting a buffered
   loop body (unrolling needs to find `if`/`goto`). */
int JS_WhaleTokIsKw(int tok, int w);
/* the integer-literal token, for spelling an unrolled induction variable. */
int JS_WhaleTokCInt(void);
/* the floating-literal token. Lets the generator tell a numeric literal from
   a variable in the token stream: only a literal's token carries its value in
   the sink's number array. */
int JS_WhaleTokCDouble(void);
/* the token id for an identifier (token-table lookup, same id for same name). */
int JS_WhaleTokIdent(const char *name);

/* ---- host symbols the generated code calls but nothing else declares ----

   These four are named by emitted tokens and registered in whale_host_syms,
   yet they had no declaration here - so on a DLL build they were not in the
   export table and TinyCC could not resolve them. The static build hid it:
   whalejs.exe links them directly and never consults an export table, which
   is why only the DLL shape would have failed, at runtime, mid-compile.
   tools/check_exports.py compares whale_host_syms against the DLL and is what
   found them. */
JS_EXTERN int JS_WhaleToInt32(double d);
JS_EXTERN int JS_WhaleGetGlobalNum(JSContext *ctx, int atom, double *out);
JS_EXTERN JSValue JS_WhaleUndefined(JSContext *ctx);
/* The boxing helpers the generated wrapper calls: unbox an argument, box a
   result. Defined in whale_jit.c itself, which is why they were easy to miss -
   nothing outside that file had to name them, and the static build links them
   without an export table. */
JS_EXTERN JSValue whale_jit_box_num(JSContext *ctx, double d);
JS_EXTERN int whale_jit_unbox_num(JSContext *ctx, JSValue v, double *out);
JS_EXTERN JSValue JS_WhaleNewFloat64(JSContext *ctx, double d);
JS_EXTERN JSValue JS_WhaleNewBool(JSContext *ctx, int b);
/* The direct emitter's call gate: generated code reaches a wwx64 core through
   this instead of a tcc_add_symbol'd pointer, so the name has to be exported
   exactly like the rest. */
JS_EXTERN double whale_wwx64_call(int id, void *ctx, JSValue *args, double *An,
                                  int *deopt, JSValue *ret_obj, void *var_refs);

#endif /* WHALE_JIT_H */
