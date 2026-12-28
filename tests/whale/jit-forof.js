'use strict';
// `for (const v of arr)` used to be refused by the JIT: for_of_next pops
// [iter_obj, next, catch_offset], all three opaque, and the step emitter's
// "operand 1+ must be a number" rule turned it away. Then `s += v` had no arm
// for one side parked and one side a double.
//
// Both are fixed, so every shape below must compile AND agree with the
// interpreter. Each case is warmed past the hot threshold first, so the
// assertion runs against the compiled body.

var checks = 0;
function eq(a, b, what) {
  if (a !== b) throw new Error(what + ': got ' + JSON.stringify(a) + ', want ' + JSON.stringify(b));
  checks++;
}

// ---------------------------------------------------------------- shape 1
// The plain accumulate: a numeric local plus a value from the iterator.
function sumOf(arr, n) {
  var s = 0;
  for (var i = 0; i < n; i++) {
    for (var v of arr) s += v;
  }
  return s;
}
var nums = [1, 2, 3, 4, 5];
for (var i = 0; i < 200; i++) sumOf(nums, 2);
eq(sumOf(nums, 3), 45, 'sum of a number array');
eq(sumOf([10], 4), 40, 'single element array');
eq(sumOf([], 5), 0, 'empty array');

// ---------------------------------------------------------------- shape 2
// `s = s + v` spelled out, which is a different opcode pair.
function sumOf2(arr, n) {
  var s = 0;
  for (var i = 0; i < n; i++) {
    for (var v of arr) { var t = s + v; s = t; }
  }
  return s;
}
for (var i = 0; i < 200; i++) sumOf2(nums, 2);
eq(sumOf2(nums, 3), 45, 'explicit s = s + v');

// ---------------------------------------------------------------- shape 3
// A string accumulator: the sum is not a number, so the arm has to deopt
// rather than guess. The answer must still be right.
function concatOf(arr, n) {
  var s = '';
  for (var i = 0; i < n; i++) {
    for (var v of arr) s = s + v;
  }
  return s.length;
}
for (var i = 0; i < 200; i++) concatOf(nums, 2);
eq(concatOf(nums, 2), 10, 'string accumulator length');

// ---------------------------------------------------------------- shape 4
// The iterator protocol on something that is not an array: a generator.
function* gen() { yield 1; yield 2; yield 3; }
function sumGen(n) {
  var s = 0;
  for (var i = 0; i < n; i++) {
    for (var v of gen()) s += v;
  }
  return s;
}
for (var i = 0; i < 200; i++) sumGen(2);
eq(sumGen(3), 18, 'generator iterator');

// ---------------------------------------------------------------- shape 5
// break out of the loop: iterator_close runs on the way out.
function firstBig(arr, n) {
  var s = 0;
  for (var i = 0; i < n; i++) {
    for (var v of arr) {
      if (v > 3) break;
      s += v;
    }
  }
  return s;
}
for (var i = 0; i < 200; i++) firstBig(nums, 2);
eq(firstBig(nums, 3), 18, 'break out of for-of');

// ---------------------------------------------------------------- shape 6
// A value that is an object, so the accumulate must deopt and the
// interpreter must produce the string.
function joinKeys(arr, n) {
  var s = '';
  for (var i = 0; i < n; i++) {
    for (var v of arr) s += v.k;
  }
  return s;
}
var objs = [{ k: 'a' }, { k: 'b' }];
for (var i = 0; i < 200; i++) joinKeys(objs, 2);
eq(joinKeys(objs, 3), 'ababab', 'object elements');

// ---------------------------------------------------------------- shape 7
// The loop body is emitted out of bytecode order: `for (v of arr)` opens with
// `for_of_start; goto cont; body: put_loc; ...; cont: for_of_next; if_false
// body`, so the body's only incoming edge is the back edge. It has to be
// rotated behind the continuation - and it has to stay inside the enclosing
// loop, or the outer loop's counter is never incremented and the function
// never returns.
function nested(arr, n) {
  var s = 0;
  for (var i = 0; i < n; i++) {
    for (var v of arr) s += v;
  }
  return s;
}
for (var i = 0; i < 200; i++) nested(nums, 2);
eq(nested(nums, 3), 45, 'rotated body stays in the outer loop');

// ---------------------------------------------------------------- shape 8
// The rotated body is reached through a call, so the enclosing loop has a
// call site as well as the rotation.
function mkArr() { return nums; }
function nestedCall(n) {
  var s = 0;
  for (var i = 0; i < n; i++) {
    for (var v of mkArr()) s += v;
  }
  return s;
}
for (var i = 0; i < 200; i++) nestedCall(2);
eq(nestedCall(3), 45, 'rotated body with a call in the loop');

// ---------------------------------------------------------------- shape 9
// A for-in loop has the same shape (`for_in_start; goto cont; put_loc; ...`).
function countKeys(o, n) {
  var c = 0;
  for (var i = 0; i < n; i++) {
    for (var k in o) c += 1;
  }
  return c;
}
var obj = { x: 1, y: 2, z: 3 };
for (var i = 0; i < 200; i++) countKeys(obj, 2);
eq(countKeys(obj, 4), 12, 'for-in count');

if (checks !== 11)
  throw new Error('expected 11 checks, ran ' + checks);

console.log('jit-forof: ok (' + checks + ' checks)');
