'use strict';
// Top-level (module body) loops and one-shot looping functions.
//
// A module body is called exactly once. The JIT used to compile it only from
// the back edge - after the loop had already run - so the one call it ever got
// stayed interpreted. Eager compilation now covers it: the function with a
// loop is compiled before its first call runs, provided it does not build a
// closure on that same call (that path needs the frame's own var_refs array,
// which is still NULL on the first call).
//
// Everything here is written at top level on purpose: the module body's
// variables are var_refs (closure cells), not locals, and that is the shape
// the downstream report was about.
var checks = 0;
function eq(a, b, what) {
  if (a !== b) throw new Error(what + ': got ' + a + ', want ' + b);
  checks++;
}

// ---------------------------------------------------------------- shape 1
// The reported shape: a for loop written directly in the module body.
var acc = 0;
for (var i = 0; i < 20000; i++) acc = (acc + (i & 7)) | 0;
eq(acc, 70000, 'top-level var loop');

// ---------------------------------------------------------------- shape 2
// let/const at top level are var_refs too (TDZ-checked reads and writes).
let lacc = 0;
for (let j = 0; j < 20000; j++) lacc = (lacc + (j & 7)) | 0;
eq(lacc, 70000, 'top-level let loop');

// ---------------------------------------------------------------- shape 3
// The same loop with the accumulator a module-level binding read and written
// from a helper, so the loop body has a call in it.
var total = 0;
function bump(x) { return x + 1; }
for (var k = 0; k < 2000; k++) total = bump(total);
eq(total, 2000, 'top-level loop with a call in the body');

// ---------------------------------------------------------------- shape 4
// A function called once that loops: the one-shot shape eager compilation was
// built for. Its loop must give the same answer as the interpreter.
function once(n) {
  var s = 0;
  for (var q = 0; q < n; q++) s = (s + (q & 7)) | 0;
  return s;
}
eq(once(20000), 70000, 'one-shot looping function');

// ---------------------------------------------------------------- shape 5
// A loop that builds a closure per iteration must not be eagerly compiled on
// its first call (the frame's var_refs array is not populated yet). It must
// still give the right answer, and the closures must capture per-iteration
// values.
function mk(n) {
  var out = [];
  for (var q = 0; q < n; q++) out.push(function () { return q; });
  return out;
}
var fs = mk(4);
eq(fs.length, 4, 'loop closures length');
eq(fs[0]() + fs[3](), 8, 'loop closures capture');   // var q: one shared cell, both see 4

// ---------------------------------------------------------------- shape 6
// try/catch is excluded from eager compilation (a pending exception would be
// reported twice); the answer must still be right.
var caught = 0;
for (var m = 0; m < 100; m++) {
  try {
    if (m & 1) throw new Error('odd');
    caught++;
  } catch (e) {
    caught += 2;
  }
}
eq(caught, 150, 'top-level try/catch loop');

// ---------------------------------------------------------------- shape 7
// Object literals and method calls at top level (the module body's other
// ordinary shape) - the loop must still compile and answer correctly.
var o = { v: 1, inc: function (d) { this.v += d; return this.v; } };
for (var p = 0; p < 1000; p++) o.inc(p & 3);
eq(o.v, 1 + 1500, 'top-level method loop');

console.log('jit-toplevel-loop: ok (' + checks + ' checks)');
