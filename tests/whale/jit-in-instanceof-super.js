'use strict';
// `in`, `instanceof` and `get_super` used to bail the whole function: none of
// them had an arm and none was in WHALE_STEP_COVERED, so the step path refused
// them at its first gate and the surrounding function went back to the
// interpreter. They are all single-instruction hand-overs now.
//
// The three shapes below each put the opcode inside a loop that is otherwise
// numeric, so the function only compiles if the hand-over works - and the
// loop counts are large enough that the JIT tier is reached.

var checks = 0;
function eq(a, b, what) {
  if (a !== b) throw new Error(what + ': got ' + JSON.stringify(a) + ', want ' + JSON.stringify(b));
  checks++;
}

// ---------------------------------------------------------------- `in`
// The key is a string, which is what makes the step path's "operand 1+ must be
// a number" rule matter: without the proto-op exemption `in` is refused there.
var box = { a: 1, b: 2 };
function countIn(n) {
  var t = 0;
  for (var i = 0; i < n; i++) {
    if ('a' in box) t += 1;
    if ('zz' in box) t += 100;
  }
  return t;
}
for (var i = 0; i < 200; i++) countIn(2);
eq(countIn(5), 5, 'in with a string key');

// A key that is not a string goes through to_propkey first.
function countInKey(n, k) {
  var t = 0;
  for (var i = 0; i < n; i++) if (k in box) t += 1;
  return t;
}
for (var i = 0; i < 200; i++) countInKey(2, 'b');
eq(countInKey(5, 'b'), 5, 'in with a variable key');

// A non-object right operand throws, and it must throw rather than answer.
function inThrows() {
  try { return 'a' in 1; } catch (e) { return e instanceof TypeError; }
}
eq(inThrows(), true, 'in on a non-object throws');

// ---------------------------------------------------------------- `instanceof`
function Base() {}
function Derived() {}
Derived.prototype = Object.create(Base.prototype);
function countInst(n, o) {
  var t = 0;
  for (var i = 0; i < n; i++) {
    if (o instanceof Base) t += 1;
    if (o instanceof Array) t += 100;
  }
  return t;
}
var d = new Derived();
for (var i = 0; i < 200; i++) countInst(2, d);
eq(countInst(5, d), 5, 'instanceof a base class');
eq(countInst(5, []), 500, 'instanceof Array');

// ---------------------------------------------------------------- `super`
// `super.m()` compiles to get_super + get_field2 + call_method: the prototype
// read is the opcode under test, the call around it is what makes the function
// big enough to be worth compiling at all.
class A {
  m() { return 1; }
  get v() { return 10; }
}
class B extends A {
  m() { return super.m() + 1; }
  get v() { return super.v + 1; }
}
function useSuper(n) {
  var t = 0;
  for (var i = 0; i < n; i++) {
    var b = new B();
    t += b.m() + b.v;
  }
  return t;
}
for (var i = 0; i < 200; i++) useSuper(2);
eq(useSuper(3), 3 * (2 + 11), 'super method and getter');
eq(new B().m(), 2, 'super.m() direct');

if (checks !== 7)
  throw new Error('expected 7 checks, ran ' + checks);

console.log('jit-in-instanceof-super: ok (' + checks + ' checks)');
