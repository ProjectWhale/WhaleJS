'use strict';
// A class constructor with a field initialiser (`class C { y = 7; ... }`)
// compiles its initialiser into a separate function whose bytecode starts
// with OP_special_object (the home object). That function is invoked as a
// method, so `sf->is_constructor` is 0 - and the generator emitted a
// JS_WhaleCheckCtor guard for it anyway.
//
// The cause was a missing `break;` at the end of `case OP_special_object` in
// whale_jit_gen: the switch fell through into `case OP_check_ctor`. Every
// function whose prologue contains a special_object (class fields init,
// `arguments`, home object) therefore threw
//   TypeError: class constructors must be invoked with 'new'
// as soon as it got hot enough to compile - which is why a script that ran
// fine on the interpreter died after the JIT kicked in.
//
// Each shape is run hot enough to compile (the loop drives the counter past
// the threshold) and checked against the interpreter's answer.
var checks = 0;
function eq(a, b, what) {
  if (a !== b) throw new Error(what + ': got ' + a + ', want ' + b);
  checks++;
}

// ---------------------------------------------------------------- shape 1
// The reported shape: a class with an instance field, constructed in a loop.
function fieldLoop() {
  class F { y = 7; constructor(x) { this.x = x; } }
  var s = 0;
  for (var i = 0; i < 400; i++) { var f = new F(i); s += f.x + f.y; }
  return s;
}
eq(fieldLoop(), 400 * 399 / 2 + 400 * 7, 'instance field in a loop');

// ---------------------------------------------------------------- shape 2
// The same, with the class expression inside a function that is itself hot.
function makeAndUse(n) {
  class G { y = 3; constructor(v) { this.v = v; } }
  var s = 0;
  for (var i = 0; i < n; i++) s += new G(i).y;
  return s;
}
eq(makeAndUse(400), 1200, 'field initialiser, class per call');

// ---------------------------------------------------------------- shape 3
// A static field adds a second class-fields-init function (the static one).
function staticField() {
  class S { static n = 3; y = 1; constructor(x) { this.x = x; } }
  var s = 0;
  for (var i = 0; i < 400; i++) s += new S(i).x + S.n + new S(i).y;
  return s;
}
eq(staticField(), 400 * 399 / 2 + 400 * 4, 'static and instance fields');

// ---------------------------------------------------------------- shape 4
// A derived class: the initialiser runs after super(), and the base
// constructor's own check_ctor must still be in place (it is entered with
// `new`, so it must not throw).
function derived() {
  class B { constructor(x) { this.x = x; } }
  class D extends B { y = 2; constructor(x) { super(x); } }
  var s = 0;
  for (var i = 0; i < 400; i++) { var d = new D(i); s += d.x + d.y; }
  return s;
}
eq(derived(), 400 * 399 / 2 + 800, 'derived class with a field');

// ---------------------------------------------------------------- shape 5
// The guard must still fire for a real non-`new` call: a class constructor
// invoked as a plain function has to throw, hot or not.
function stillThrows() {
  class T { constructor(x) { this.x = x; } }
  var threw = 0;
  for (var i = 0; i < 400; i++) {
    try { T(i); } catch (e) { threw++; }
  }
  return threw;
}
eq(stillThrows(), 400, 'calling a class without new still throws');

// ---------------------------------------------------------------- shape 6
// `arguments` uses OP_special_object too, and so does a method's home
// object: both were poisoning the same way.
function argShape(a, b) {
  var s = 0;
  for (var i = 0; i < 400; i++) s += arguments.length + a + b;
  return s;
}
eq(argShape(1, 2), 400 * 5, 'arguments object in a loop');

// ---------------------------------------------------------------- shape 7
// A plain leaf function compiled after all of the above must still go native
// and answer correctly (a failed unit used to poison later compiles too).
function leaf(a) { return a * 2 + 1; }
var sum = 0;
for (var i = 0; i < 400; i++) sum += leaf(i);
eq(sum, 400 * 399 + 400, 'a leaf function after the shapes above');

console.log('jit-class-field-ctor: ok (' + checks + ' checks)');
