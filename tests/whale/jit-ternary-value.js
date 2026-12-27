'use strict';
// Three shapes that used to refuse to compile (the answer was right, the
// function ran on the interpreter). Each is a type-flow gap, not a wrong
// answer, so only a "did it compile" signal catches them - and the way to
// assert that is to run the shape hot enough that the JIT installs, then
// check the answer. A shape that still refuses gives the right answer too,
// which is why these assertions alone cannot prove the fix; the bail census
// (`WHALE_JIT_DUMP=1`, grep "gave up") is what does. They stay here as the
// regression gate for the answer, and as the minimal reproducers.
//
//   1. `c ? o.s : 1` - the ternary compiles to `<a>; goto L; <b>; L:`, so the
//      field read is followed by an unconditional jump. The value-use walk
//      gave up on the jump, the read took the opaque-value arm, and at the
//      join VAL met ICONST and merged to UNKNOWN.
//   2. `(s + f(i)) & 0xffff` - the sum comes back from a call as a parked
//      value, and the bitwise arm required numbers on both sides.
//   3. a closure over a captured variable - the outer function could not
//      compile, so the inner one was never hot; once it was, wwx64 took it
//      over and faulted (the closure gate the comment described was missing).

var checks = 0;
function eq(a, b, what) {
  if (a !== b) throw new Error(what + ': got ' + JSON.stringify(a) + ', want ' + JSON.stringify(b));
  checks++;
}

var fails = [];
function shape(name, fn) {
  var errs = [];
  function part(f) { try { f(); } catch (e) { errs.push(e.message); } }
  try { fn(part); } catch (e) { errs.push(e.message); }
  if (errs.length) fails.push(name + ' -> ' + errs.join(' | '));
}

// ---------------------------------------------------------------- shape 1
// The ternary value feeding arithmetic.
function ternAdd(c, o) { return (c ? o.s : 1) + 1; }
function ternRet(c, o) { return c ? o.s : 1; }
function ternBoth(c, o) { var v = c ? o.s : 1; return v * 2; }

shape('ternary value', function (part) {
  var o = { s: 5 };
  for (var i = 0; i < 400; i++) { ternAdd(true, o); ternRet(true, o); ternBoth(true, o); }
  part(function () {
    eq(ternAdd(true, o), 6, 'ternAdd true');
    eq(ternAdd(false, o), 2, 'ternAdd false');
  });
  part(function () {
    eq(ternRet(true, o), 5, 'ternRet true');
    eq(ternRet(false, o), 1, 'ternRet false');
  });
  part(function () {
    eq(ternBoth(true, o), 10, 'ternBoth true');
    eq(ternBoth(false, o), 2, 'ternBoth false');
  });
});

// The same join with both arms numeric - the control that always compiled.
function ternNums(c, a, b) { return (c ? a : b) + 1; }
shape('ternary numeric control', function (part) {
  for (var i = 0; i < 400; i++) ternNums(true, i, i + 1);
  part(function () {
    eq(ternNums(true, 10, 20), 11, 'numeric true');
    eq(ternNums(false, 10, 20), 21, 'numeric false');
  });
});

// ---------------------------------------------------------------- shape 2
// A call result (parked value) feeding a bitwise op.
function callee(x) { return x + 1; }
function bitopAfterCall(n) {
  var s = 0;
  for (var i = 0; i < n; i++) s = (s + callee(i)) & 0xffff;
  return s;
}
shape('bitwise on a call result', function (part) {
  for (var i = 0; i < 200; i++) bitopAfterCall(20);
  part(function () {
    // sum_{i=0}^{9} (i+1) = 55
    eq(bitopAfterCall(10), 55, 'bitop after call');
  });
});

// The other two bitwise ops, and a mask that actually truncates.
function bitopOrXor(n) {
  var s = 0;
  for (var i = 0; i < n; i++) {
    s = (s | callee(i)) & 0xff;
    s = (s ^ callee(i)) & 0xff;
  }
  return s;
}
shape('or and xor on a call result', function (part) {
  for (var i = 0; i < 200; i++) bitopOrXor(20);
  part(function () {
    // i=0: (0|1)&255=1, 1^1=0; i=1: (0|2)=2, 2^2=0; ... every pair returns 0
    eq(bitopOrXor(10), 0, 'or/xor after call');
  });
});

// A string operand: the coercion has to be the engine's ToInt32, not a cast.
function bitopOnString(s) { return s & 0xffff; }
shape('bitwise on a string', function (part) {
  for (var i = 0; i < 200; i++) bitopOnString('12');
  part(function () {
    eq(bitopOnString('12'), 12, 'string & mask');
    eq(bitopOnString('abc'), 0, 'non-numeric string & mask');
  });
});

// ---------------------------------------------------------------- shape 3
// A closure over captured variables, called from a hot loop.
function mk(a, b) { return function (x) { return a + b + x; }; }
function closureRun(n) {
  var f = mk(1, 2);
  var s = 0;
  for (var i = 0; i < n; i++) s = (s + f(i)) & 0xffff;
  return s;
}
shape('closure in a hot loop', function (part) {
  for (var i = 0; i < 200; i++) closureRun(20);
  part(function () {
    // sum_{i=0}^{9} (3 + i) = 30 + 45 = 75
    eq(closureRun(10), 75, 'closure run');
  });
});

// A closure that writes captured state, so the cell is both read and written.
function mkCounter() {
  var n = 0;
  return function (s) { for (var i = 0; i < s; i++) n = n + 1; return n; };
}
function counterRun(n) {
  var c = mkCounter();
  c(10);
  var r = 0;
  for (var i = 0; i < n; i++) r = c(3);
  return r;
}
shape('closure writing captured state', function (part) {
  for (var i = 0; i < 200; i++) counterRun(20);
  part(function () {
    eq(counterRun(10), 40, 'counter run');
  });
});

if (fails.length)
  throw new Error(fails.length + ' shape(s) failed:\n  ' + fails.join('\n  '));

console.log('jit-ternary-value: ok (' + checks + ' checks)');
