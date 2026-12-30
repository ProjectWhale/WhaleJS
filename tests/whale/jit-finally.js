/* try/catch/finally inside a loop. Two separate things have to hold for this to
   work at all:

   1. `gosub`/`ret` - the finally body is entered from every path that has to run
      it, and the interpreter carries the return address as a JS int on the
      operand stack. The generator has no representation for that value, so each
      gosub site gets a compile-time id and `ret` dispatches on it.

   2. The frame has to reserve object slots. This function parks the thrown
      object in a slot inside the try body, and the slot cursor falls back to 0
      by the time the body ends - so a frame sized from the final cursor reserves
      nothing and the helper writes over var_refs. The size comes from the
      high-water mark instead.

   `check` is the value node prints; the run below is what makes the frame
   layout matter (one call is not enough to reach the compiled version). */
function run(n) {
    var acc = 0;
    for (var i = 0; i < n; i++) {
        try {
            if (i & 3) throw new Error("x" + (i & 7));
            acc = (acc + 1) & 0xffff;
        } catch (e) {
            acc = (acc + 2) & 0xffff;
        } finally {
            acc = (acc ^ 1) & 0xffff;
        }
    }
    return acc;
}

/* finally with no catch: the exception is rethrown after the finally body. */
function rethrow(n) {
    var log = 0;
    for (var i = 0; i < n; i++) {
        try {
            try {
                if (i & 1) throw new Error("e" + i);
                log = (log + 1) & 0xffff;
            } finally {
                log = (log + 3) & 0xffff;
            }
        } catch (e) {
            log = (log + 7) & 0xffff;
        }
    }
    return log;
}

/* `return` inside try still runs the finally body before the value leaves. */
function retFinally(n) {
    var acc = 0;
    for (var i = 0; i < n; i++) {
        acc = (function (k) {
            try {
                return k * 2;
            } finally {
                acc = (acc + 1) & 0xffff;
            }
        })(i);
    }
    return acc;
}

var check = 0;
for (var k = 0; k < 3; k++)
    check = run(500);
check = check * 1000003 + rethrow(500);
check = check * 1000003 + retFinally(500);
console.log("check=" + check);
