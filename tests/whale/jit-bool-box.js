'use strict';
// A comparison result is a boolean, but the generator's numeric domain carries
// it as 0/1. Every place that hands a value to the host has to box it as a JS
// boolean instead of a double, or `typeof` says 'number' and `=== true` fails.
//
// The check is deliberately on `typeof` and `===`, not on truthiness: a boxed
// 0/1 passes every `if (x)` test, so only a type-sensitive assertion catches it.
//
// Each shape is warmed up (the JIT body is installed after the hot threshold)
// and then asserted, so the store is exercised from compiled code as well as
// from the interpreter.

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
// Object literal field defined from a comparison.
function litField(a, b) {
  var o = { flag: a === b, n: 1 };
  return o;
}
shape('object literal field', function (part) {
  for (var i = 0; i < 200; i++) litField(i, i);
  part(function () {
    var o = litField(1, 1);
    eq(typeof o.flag, 'boolean', 'literal field typeof');
    eq(o.flag, true, 'literal field true');
    eq(typeof o.n, 'number', 'literal sibling stays number');
  });
  part(function () {
    var o = litField(1, 2);
    eq(typeof o.flag, 'boolean', 'literal field typeof (false)');
    eq(o.flag, false, 'literal field false');
  });
});

// ---------------------------------------------------------------- shape 2
// Array element stored from a comparison, and an array literal element.
function arrSet(a, b) {
  var a2 = [];
  a2[0] = a === b;
  a2[1] = a !== b;
  return a2;
}
shape('array element store', function (part) {
  for (var i = 0; i < 200; i++) arrSet(i, i);
  part(function () {
    var r = arrSet(3, 3);
    eq(typeof r[0], 'boolean', 'arr[0] typeof');
    eq(r[0], true, 'arr[0] true');
    eq(typeof r[1], 'boolean', 'arr[1] typeof');
    eq(r[1], false, 'arr[1] false');
  });
});

function arrLit(a, b) {
  return [a === b, a < b, a > b];
}
shape('array literal element', function (part) {
  for (var i = 0; i < 200; i++) arrLit(i, i);
  part(function () {
    var r = arrLit(1, 2);
    eq(typeof r[0], 'boolean', 'lit[0] typeof');
    eq(r[0], false, 'lit[0] false');
    eq(r[1], true, 'lit[1] true');
    eq(r[2], false, 'lit[2] false');
  });
});

// ---------------------------------------------------------------- shape 3
// put_field: assigning a comparison to an existing object's property.
function putField(o, a, b) {
  o.ok = a === b;
  return o;
}
shape('put_field', function (part) {
  var o = { ok: null };
  for (var i = 0; i < 200; i++) putField(o, i, i);
  part(function () {
    putField(o, 1, 2);
    eq(typeof o.ok, 'boolean', 'put_field typeof');
    eq(o.ok, false, 'put_field false');
  });
});

// ---------------------------------------------------------------- shape 4
// put_var_ref: the same store through a closure variable.
function makeClosure() {
  var box = { v: null };
  return function (a, b) { box.v = a === b; return box; };
}
shape('put_var_ref via closure', function (part) {
  var f = makeClosure();
  for (var i = 0; i < 200; i++) f(i, i);
  part(function () {
    var box = f(5, 6);
    eq(typeof box.v, 'boolean', 'closure store typeof');
    eq(box.v, false, 'closure store false');
  });
});

// ---------------------------------------------------------------- shape 5
// The value read back out of a boolean-typed local and stored again.
function roundTrip(a, b) {
  var t = a === b;
  var o = { t: t };
  return o;
}
shape('local round trip', function (part) {
  for (var i = 0; i < 200; i++) roundTrip(i, i);
  part(function () {
    var o = roundTrip(7, 7);
    eq(typeof o.t, 'boolean', 'round trip typeof');
    eq(o.t, true, 'round trip true');
  });
});

// ---------------------------------------------------------------- shape 6
// A boolean returned straight out of the function must stay a boolean too.
function retBool(a, b) { return a === b; }
shape('return value', function (part) {
  for (var i = 0; i < 200; i++) retBool(i, i);
  part(function () {
    eq(typeof retBool(2, 2), 'boolean', 'return typeof');
    eq(retBool(2, 2), true, 'return true');
    eq(retBool(2, 3), false, 'return false');
  });
});

// ---------------------------------------------------------------- shape 7
// The mixed case: a numeric store on the same object shape must not turn the
// boolean field into a number, and vice versa.
function mixed(o, a, b, n) {
  o.flag = a === b;
  o.num = n;
  return o;
}
shape('mixed numeric and boolean fields', function (part) {
  var o = { flag: null, num: 0 };
  for (var i = 0; i < 200; i++) mixed(o, i, i, i);
  part(function () {
    mixed(o, 1, 2, 9);
    eq(typeof o.flag, 'boolean', 'mixed flag typeof');
    eq(o.flag, false, 'mixed flag false');
    eq(typeof o.num, 'number', 'mixed num typeof');
    eq(o.num, 9, 'mixed num value');
  });
});

if (fails.length)
  throw new Error(fails.length + ' shape(s) failed:\n  ' + fails.join('\n  '));

console.log('jit-bool-box: ok (' + checks + ' checks)');
