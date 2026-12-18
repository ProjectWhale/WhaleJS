/* Memoisation must give up on a function it cannot serve.

   `pure` here means "the JIT compiled it and it reads no global", which says
   nothing about reuse. `wide` is called with a fresh argument every time: a
   table of that size misses on every call, so the lookup pays a full scan and
   the insert eventually pays an eviction sweep - all to store a result nothing
   will ask for again. `narrow` is the opposite shape: same argument, so the
   table answers and the body does not run.

   The observable difference is time, and only in the debug build (the disable
   prints under WHALE_JIT_DUMP). What this file checks is the part that has to
   hold in every build: the answers stay correct on both sides of the switch. */

function eq(what, got, want)
{
    if (got !== want) {
        console.log("FAIL: " + what + ": got " + got + ", want " + want);
        throw new Error("mismatch: " + what);
    }
}

function wide(x) { return x * 3 + 1; }        /* never called twice the same */
function narrow(x) { return x * 2 + 7; }      /* always the same argument */

var i, acc = 0;

/* Warm both up past the JIT threshold, then keep going: `wide` sees 20000
   distinct arguments, which is what makes its table miss every time. */
for (i = 0; i < 20000; i++) {
    acc += wide(i);
    acc += narrow(11);
}

/* closed form: sum(3i+1, i<20000) + 20000*29 */
eq("wide", acc, 3 * (19999 * 20000 / 2) + 20000 + 20000 * 29);

/* The same functions again, after the memo decision: no behaviour change is
   allowed either way - a disabled table must fall through to the body. */
for (i = 0; i < 2000; i++) {
    acc += wide(i * 7) + narrow(11);
}
eq("wide after", acc,
   3 * (19999 * 20000 / 2) + 20000 + 20000 * 29 +
   3 * (7 * (1999 * 2000 / 2)) + 2000 + 2000 * 29);

console.log("memo-adaptive: ok");
