'use strict';
// `this.i++` followed by a read-back of `this.i` leaves the field one too
// large on every call but the first, because the deopt exit replays the whole
// function body.
//
// The compiled body fuses `this.i++` into a read-modify-write of the object
// field, then reads the field back into `start`. When a later operation takes
// the deopt exit - and any exit does, even just reading `this.s.length` - the
// host resumes from pc 0 and runs the frame again from the top. That replay
// re-applies `this.i++` on top of the store the compiled body already made, so
// the field comes out 2 instead of 1 and `start` reads 2. Locals are
// re-initialised by the replay, which is why the same shape over a plain local
// counter is correct; a field is not.
//
// Measured at the default threshold: four fresh `new P()` objects each called
// once through m() returned [".dev", "dev", "dev", "dev"] instead of four
// ".dev". The first call is right because the JIT body is only installed while
// or after it runs; every later call takes the deopt. WHALE_JIT_HOT=1 measures
// the same, so this is not a threshold effect.
//
// The trigger is not tied to one operation. Reading `this.s.length` in the
// loop bound is already enough: a length-only variant and an index-read-only
// variant both returned the wrong `start` on each call after the first
// ([1, 2, 2, 2] where the interpreter gives [1, 1, 1, 1]). Removing every
// deopt source (returning a constant instead of slicing) is what makes it
// correct. So any deopt exit replays the frame from pc 0 and re-applies the
// increment, whatever tripped it; where the loop bound comes from is
// irrelevant, which is why the length-cached shapes 4 and 5 fail as well.
//
// The replay exit is budgeted, and the budget is checked in the same call that
// increments it: quickjs.c takes the re-arm path only while
// `(whale_deopt == 1 || whale_deopt == 3) && ++b->whale_deopt_count < 8`. The
// eighth deopting call therefore still replays and still returns the wrong
// value, retiring the compiled body in that same call; only the next call is
// interpreted from the start and correct again. Measured on one body over 14
// calls the cursor went 5,7,9,11,13,15,17,19,21,22,23,24,25,26: the first call
// is interpreted, calls 2..9 each add 2, calls 10 onward add 1. Do not warm
// these functions up before asserting: the warm-up burns the budget and the
// test would go green for the wrong reason.
//
// Each shape runs in its own try/catch and the failures are thrown together at
// the end, so one bad shape cannot hide the state of the others.

var checks = 0;
// Both arguments are JSON text; every call site stringifies exactly once. `!==`
// keeps the comparison type-safe, but JSON text cannot tell null from
// undefined (`JSON.stringify([undefined])` is `[null]`), which is why the null
// entries in the expectations below must stay spelled out.
function eq(a, b, what) {
  if (a !== b) throw new Error(what + ': got ' + a + ', want ' + b);
  checks++;
}

// `part` runs one assertion on its own so a failure in the first does not hide
// the result of the second in shapes that check two things at once.
var fails = [];
function shape(name, fn) {
  var errs = [];
  function part(f) { try { f(); } catch (e) { errs.push(e.message); } }
  try { fn(part); } catch (e) { errs.push(e.message); }
  if (errs.length) fails.push(name + ' -> ' + errs.join(' | '));
}

// ---------------------------------------------------------------- shape 1
// The reported shape: the field is incremented and then read back as the start
// of a slice into the string it also walks.
class P {
  constructor() { this.i = 0; this.s = '(.dev)'; }
  m() {
    this.i++;
    const start = this.i;
    while (this.i < this.s.length) {
      if (this.s[this.i] === ')') return this.s.slice(start, this.i);
      this.i++;
    }
    return null;
  }
}

shape('fresh objects m()', function () {
  var got = [];
  for (var a = 0; a < 4; a++) got.push(new P().m());
  eq(JSON.stringify(got), JSON.stringify(['.dev', '.dev', '.dev', '.dev']),
     'fresh objects m()');
});

// ---------------------------------------------------------------- shape 2
// Same body as shape 1, on its own class, so it has its own deopt budget and
// its result does not depend on how many calls shape 1 already made.
//
// Invariants from the interpreter: s is '(.dev)' (length 6), so the first call
// walks the cursor from 1 to 5, finds ')' at index 5, returns slice(1, 5) ===
// '.dev' and leaves i at 5. From then on the increment lands on 6, which is not
// < 6, so the loop body never runs again: each call returns null and advances
// i by exactly one.
//
// Measured with the defect: values [".dev", null x5] (the first call is still
// interpreted and correct) and cursors [5, 7, 9, 11, 13, 15] - every call inside
// the budget replays both increments and skips a cursor value.
class P2 {
  constructor() { this.i = 0; this.s = '(.dev)'; }
  m() {
    this.i++;
    const start = this.i;
    while (this.i < this.s.length) {
      if (this.s[this.i] === ')') return this.s.slice(start, this.i);
      this.i++;
    }
    return null;
  }
}

shape('one object m() x6', function (part) {
  var p = new P2();
  var vals = [], cursors = [];
  for (var b = 0; b < 6; b++) { vals.push(p.m()); cursors.push(p.i); }
  part(function () {
    eq(JSON.stringify(vals), JSON.stringify(['.dev', null, null, null, null, null]),
       'one object m() x6 values');
  });
  part(function () {
    eq(JSON.stringify(cursors), JSON.stringify([5, 6, 7, 8, 9, 10]),
       'one object m() x6 cursor');
  });
});

// ---------------------------------------------------------------- shape 3
// The loop body never runs: the cursor starts at s.length, so the only work
// m() does is the increment plus the range check, and `start` only feeds the
// unreachable return. Measured with the defect: [6, 7, 7] - the replay still
// doubles the increment on every object after the first, even with an
// untouched loop.
class Q {
  constructor() { this.i = 5; this.s = '(.dev'; }
  m() {
    this.i++;
    const start = this.i;
    while (this.i < this.s.length) {
      if (this.s[this.i] === ')') return this.s.slice(start, this.i);
      this.i++;
    }
    return null;
  }
}

shape('empty-loop cursor', function () {
  var cursors = [];
  for (var c = 0; c < 3; c++) { var q = new Q(); q.m(); cursors.push(q.i); }
  eq(JSON.stringify(cursors), JSON.stringify([6, 6, 6]), 'empty-loop cursor');
});

// ---------------------------------------------------------------- shape 4
// Control A: the length is copied to a local before the loop, so the bound is
// a plain number comparison instead of a string-layout read. It was expected to
// bypass the defect; it does not (measured [".dev", "dev", "dev", "dev"]),
// because the replay does not depend on where the loop bound comes from.
class PA {
  constructor() { this.i = 0; this.s = '(.dev)'; }
  m2() {
    this.i++;
    const start = this.i;
    const n = this.s.length;
    while (this.i < n) {
      if (this.s[this.i] === ')') return this.s.slice(start, this.i);
      this.i++;
    }
    return null;
  }
}

shape('cached length m2()', function () {
  var got = [];
  for (var d = 0; d < 4; d++) got.push(new PA().m2());
  eq(JSON.stringify(got), JSON.stringify(['.dev', '.dev', '.dev', '.dev']),
     'cached length m2()');
});

// ---------------------------------------------------------------- shape 5
// Control B: the length is captured in the constructor, so the bound is a
// numeric field read. Same outcome as shape 4 - measured
// [".dev", "dev", "dev", "dev"].
class PB {
  constructor() { this.i = 0; this.s = '(.dev)'; this.n = this.s.length; }
  m3() {
    this.i++;
    const start = this.i;
    while (this.i < this.n) {
      if (this.s[this.i] === ')') return this.s.slice(start, this.i);
      this.i++;
    }
    return null;
  }
}

shape('field length m3()', function () {
  var got = [];
  for (var e = 0; e < 4; e++) got.push(new PB().m3());
  eq(JSON.stringify(got), JSON.stringify(['.dev', '.dev', '.dev', '.dev']),
     'field length m3()');
});

if (fails.length)
  throw new Error(fails.length + ' shape(s) failed:\n  ' + fails.join('\n  '));

console.log('jit-readback: ok (' + checks + ' checks)');
