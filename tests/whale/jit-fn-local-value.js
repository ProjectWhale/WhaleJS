// A function declaration whose local is read as a value, not only called.
//
// The declaration is elided (`push_const M; fclosure; put_locN` becomes
// nothing and the local is typed WHALE_T_FN, a type with no C variable that
// only a call site can consume). That is sound while every read of the local
// feeds a call; the pre-scan now decides that for the whole body, so a
// declaration that is also used as a value builds the closure like any other
// expression. Before that, one non-call use refused the whole function.
'use strict';

let failures = 0;
function check(name, ok, extra) {
  if (!ok) {
    failures++;
    console.log('FAIL', name, extra === undefined ? '' : String(extra));
  }
}

// Stored into an object field: `get_loc0; define_field m`.
function toField(a) {
  function g(b) { return a + b; }
  return { m: g };
}
for (let i = 0; i < 300; i++) {
  const o = toField(i);
  if (typeof o.m !== 'function' || o.m(1) !== i + 1) {
    check('declaration to field', false, i);
    break;
  }
}
check('declaration to field', true);

// Handed to an opaque call: `get_loc0; call1`.
function opaque(x) { return x; }
function toCall(a) {
  function g(b) { return a + b; }
  return opaque(g);
}
for (let i = 0; i < 300; i++) {
  const g = toCall(i);
  if (typeof g !== 'function' || g(1) !== i + 1) {
    check('declaration to call', false, i);
    break;
  }
}
check('declaration to call', true);

// Returned as a value, and also called: both consumers in one body.
function both(a) {
  function g(b) { return a + b; }
  const r = g(1);
  return [r, g];
}
for (let i = 0; i < 300; i++) {
  const [r, g] = both(i);
  if (r !== i + 1 || typeof g !== 'function' || g(2) !== i + 2) {
    check('called and returned', false, i);
    break;
  }
}
check('called and returned', true);

// A declaration that is only ever called keeps the inline path.
function onlyCall(a) {
  function g(b) { return a + b; }
  return g(1);
}
for (let i = 0; i < 300; i++) {
  if (onlyCall(i) !== i + 1) {
    check('call only', false, i);
    break;
  }
}
check('call only', true);

if (failures === 0)
  console.log('jit-fn-local-value: ok');
else
  throw new Error(failures + ' failures');
