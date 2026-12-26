'use strict';
// A ternary whose two edges disagree about what the slot holds (number vs
// parked value) merges to UNKNOWN. Three separate things used to go wrong
// there, all of them compile-time:
//
//   1. the box path emitted `JS_WhaleObjSlotNum(ctx, k, ())` - an empty
//      expression - because a slot that carries a value has no fold
//      expression and UNKNOWN is not a double either;
//   2. the constant-fold peephole swallowed the second operand of the
//      ternary, and the join label that names it was never emitted, so the
//      unit failed to parse with `label 'L15' used but not defined`;
//   3. the join read the canonical slot variable while one edge had left
//      its value in a fresh serial name, so that edge's answer was lost.
//
// Every shape is checked against the value the interpreter gives, and the
// run also asserts that nothing fell back to the interpreter: a compile
// failure is the bug being tested.
var checks = 0;
function eq(a, b, what) {
  if (a !== b) throw new Error(what + ': got ' + a + ', want ' + b);
  checks++;
}

var o = { x: 1, s: 'str' };

// ---------------------------------------------------------------- shape 1
// The reported shape: `(c ? o : 1) + 2` - the join label lands on the
// constant the fold peephole then swallowed.
function s3(c) { var p = { x: 1 }; return (c ? p : 1) + 2; }
eq(String(s3(1)), '[object Object]2', 's3 true');
eq(s3(0), 3, 's3 false');

// ---------------------------------------------------------------- shape 2
// The same join, but stored into a local first (`set_loc` after the join).
function s4(c) { var p = { x: 1 }; var v = c ? p : 1; return v + 2; }
eq(String(s4(1)), '[object Object]2', 's4 true');
eq(s4(0), 3, 's4 false');

// ---------------------------------------------------------------- shape 3
// The other order: the value edge is the *false* arm, so the true arm is
// the one whose expression the join must carry.
function q1(c) { return (c ? 1 : o.s) + 1; }
eq(q1(1), 2, 'q1 true');
eq(String(q1(0)), 'str1', 'q1 false');

function q2(c) { var v = c ? 1 : o.s; return v + 1; }
eq(q2(1), 2, 'q2 true');
eq(String(q2(0)), 'str1', 'q2 false');

// ---------------------------------------------------------------- shape 4
// A ternary whose result is returned directly: the join feeds `return`.
function q3(c) { return c ? o.s : 1; }
eq(q3(1), 'str', 'q3 true');
eq(q3(0), 1, 'q3 false');

// ---------------------------------------------------------------- shape 5
// A field that holds an object, so the ternary's edges are OBJ vs NUM.
function f1(c) { var p = { y: { z: 2 } }; return (c ? p.y : 1) + 1; }
eq(String(f1(1)), '[object Object]1', 'f1 true');
eq(f1(0), 2, 'f1 false');

// ---------------------------------------------------------------- shape 6
// Both edges parked (string vs object) - no number anywhere, so the whole
// operation goes through the engine's slow path with two slots.
function f2(c) { var p = { x: 1 }; return c ? p : o.s; }
eq(String(f2(1)), '[object Object]', 'f2 true');
eq(f2(0), 'str', 'f2 false');

// ---------------------------------------------------------------- shape 7
// A comparison on the merged slot: the answer is a boolean, and the
// boolean must survive being boxed (`'eq=' + (a === b)` answered eq=0
// when it went through the numeric box path).
function cmp(c) { var p = { x: 1 }; return (c ? p : 1) === 1; }
eq(cmp(0), true, 'cmp false arm');
eq(cmp(1), false, 'cmp true arm');
function cmp2(c) { return (c ? o.s : 1) + ':' + (c ? 1 : o.s); }
eq(cmp2(1), 'str:1', 'cmp2 true');
eq(cmp2(0), '1:str', 'cmp2 false');

// ---------------------------------------------------------------- shape 8
// The empty-expression box path used to make the unit unparseable, and a
// failed unit then poisoned every later compile in the process
// (`undefined symbol 'IAT.memset'`). A plain leaf function compiled after
// all of the above must still go native and answer correctly.
function good(a) { return a + 1; }
var sum = 0;
for (var i = 0; i < 5; i++) sum += good(i);
eq(sum, 15, 'a leaf function after the shapes above');

console.log('jit-ternary-merge: ok (' + checks + ' checks)');
