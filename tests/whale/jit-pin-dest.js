/* A pinned register must never be the destination of an arithmetic op.
 *
 * The generator marks the hottest numeric locals of a call-free loop
 * `register`, and this tree's TinyCC turns that into an extended live range:
 * the value rides in an xmm register across the whole loop instead of
 * crossing the memory bus twice per trip.
 *
 * The register is a *cache* of the variable, not a scratch - gv() skips the
 * reload while the pin's validity bit is set. So any instruction that writes
 * its result into the register silently replaces the variable: the next read
 * returns the previous computation's result. The two-operand SSE form picks
 * its destination as "the first operand", which is exactly a pin when the
 * expression starts with a live local - `s = (a + b) * c` stores into a's
 * register when a is pinned.
 *
 * The shapes below all read a loop-invariant local as the leftmost operand of
 * a chained expression (so the local is hot and gets pinned) and then check
 * the loop's value against the interpreter's. `nested` in perftest was the
 * field case: it answered -76.214 instead of -35.857 because the `* b` term
 * was multiplied by the previous trip's result. */

function deep(n) {
    var a = 1.5, b = 2.5, c = 3.5, d = 4.5, e = 5.5;
    var s = 0.0;
    for (var i = 0; i < n; i++) {
        s = (((a + b) * c - d) / (e + a) + (b * c - d * e) - a) * b + c - d + e;
    }
    return s;
}

/* plain accumulator: the pinned local is the first operand every trip */
function acc(n) {
    var base = 1.5;
    var s = 0.0;
    for (var i = 0; i < n; i++)
        s = base * 2.5 + 1.0;
    return s;
}

/* two pinned locals, one feeding the other's expression */
function chain(n) {
    var x = 2.25, y = 3.5;
    var s = 0.0;
    for (var i = 0; i < n; i++)
        s = (x + y) * 1.5;
    return s;
}

/* the pin's value must also survive a conversion-shaped expression */
function mixed(n) {
    var k = 0.5;
    var s = 0.0;
    for (var i = 0; i < n; i++)
        s = k * k + k;
    return s;
}

var fails = 0;
function check(name, got, want) {
    if (got !== want) {
        console.log("pin-dest " + name + ": got " + got + " want " + want + " FAIL");
        fails++;
    }
}

/* The reference values come from the interpreter: call each function once
 * before it is hot (the JIT installs at the 20th call), then again after. */
var warm = 200;
var refDeep = deep(6), refAcc = acc(6), refChain = chain(6), refMixed = mixed(6);

for (var i = 0; i < warm; i++) {
    deep(6);
    acc(6);
    chain(6);
    mixed(6);
}

check("deep", deep(6), refDeep);
check("acc", acc(6), refAcc);
check("chain", chain(6), refChain);
check("mixed", mixed(6), refMixed);

/* Same, with a trip count that crosses the unrollers' thresholds. */
check("deep 1000", deep(1000), deep(1000));
check("deep 9", deep(9), refDeep);

/* The perftest value, so a regression is legible: the loop's result must not
 * depend on how many trips it took to get there. */
var big = deep(20000000);
if (big !== refDeep) {
    console.log("pin-dest deep(20000000): got " + big + " want " + refDeep + " FAIL");
    fails++;
}

if (fails === 0)
    console.log("pin-dest test: ok");
else
    console.log("pin-dest test: " + fails + " FAILED");
