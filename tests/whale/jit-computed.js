'use strict';
// Computed property names and private fields used to bail the whole function:
// none of these opcodes had an arm, and the step path refused them twice over
// (not in WHALE_STEP_COVERED, and the "operand 1+ must be a number" rule).
//
// They run once per class or object definition, so handing the whole
// instruction to the engine costs nothing measurable - what matters is that
// the function around them still compiles.

var checks = 0;
function eq(a, b, what) {
  if (a !== b) throw new Error(what + ': got ' + JSON.stringify(a) + ', want ' + JSON.stringify(b));
  checks++;
}

// ---------------------------------------------------------------- shape 1
// Computed method name: define_method_computed.
var k = 'foo';
class C { [k]() { return 1; } }
function useC(n) {
  var t = 0;
  for (var i = 0; i < n; i++) t += new C().foo();
  return t;
}
for (var i = 0; i < 200; i++) useC(2);
eq(useC(3), 3, 'computed method');

// ---------------------------------------------------------------- shape 2
// Computed getter and setter: define_method_computed with op_flags.
class D {
  get [k]() { return 2; }
  set [k](v) { this._v = v; }
}
function useD(n) {
  var t = 0;
  for (var i = 0; i < n; i++) { var d = new D(); d.foo = i; t += d.foo + d._v; }
  return t;
}
for (var i = 0; i < 200; i++) useD(2);
eq(useD(3), 9, 'computed getter and setter');

// ---------------------------------------------------------------- shape 3
// A class whose name is computed: define_class_computed. The syntax is
// `class { [expr]() {} }` inside an expression position, or a class with a
// computed method - the class *name* itself cannot be computed in JS, so the
// shape that reaches this opcode is a class expression whose constructor is
// reached through a computed key.
var cn = 'E';
var E = class { [cn]() { return 3; } };
function useE(n) {
  var t = 0;
  for (var i = 0; i < n; i++) t += new E().E();
  return t;
}
for (var i = 0; i < 200; i++) useE(2);
eq(useE(3), 9, 'computed class method');

// ---------------------------------------------------------------- shape 4
// Object literal computed method: define_method_computed on a plain object.
var ok = 'm';
var o = { [ok]() { return 4; } };
function useO(n) {
  var t = 0;
  for (var i = 0; i < n; i++) t += o.m();
  return t;
}
for (var i = 0; i < 200; i++) useO(2);
eq(useO(3), 12, 'object literal computed method');

// ---------------------------------------------------------------- shape 5
// Private field: private_symbol + define_private_field + get_private_field.
class P {
  #x = 1;
  get() { return this.#x; }
}
function useP(n) {
  var t = 0;
  for (var i = 0; i < n; i++) t += new P().get();
  return t;
}
for (var i = 0; i < 200; i++) useP(2);
eq(useP(3), 3, 'private field read');

// ---------------------------------------------------------------- shape 6
// Private method: private_symbol + define_method.
class Q {
  #m() { return 5; }
  call() { return this.#m(); }
}
function useQ(n) {
  var t = 0;
  for (var i = 0; i < n; i++) t += new Q().call();
  return t;
}
for (var i = 0; i < 200; i++) useQ(2);
eq(useQ(3), 15, 'private method');

if (checks !== 6)
  throw new Error('expected 6 checks, ran ' + checks);

console.log('jit-computed: ok (' + checks + ' checks)');
