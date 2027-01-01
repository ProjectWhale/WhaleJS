'use strict';

// A transpiled iterator stores step.value in a local before passing it to
// another helper. Check identity as well as the number of observable calls.
// Replaying the whole function after a numeric deopt is not safe here.
var expected, visits = 0, caught = 0, closed = 0;
var failure = { iterator: 'closed' };
function visit(row) {
    visits++;
    if (row !== expected) throw new Error('lost iterator value: ' + row);
    if (row === failure) throw row;
}
function onError(error) {
    if (error !== failure) throw error;
    caught++;
}
function finish() { closed++; }

function dispatch(step) {
    try {
        var row = step.value;
        visit(row);
    } catch (error) {
        onError(error);
    } finally {
        finish();
    }
}

// This closure captures the local. Resolving its uninstantiated bytecode
// as a callable after visit() would repeat the visit on deopt.
function dispatchClosure(step) {
    try {
        var row = step.value;
        visit(row);
        var consume = function consume() { visit(row); };
        consume();
    } finally {
        finish();
    }
}

var rows = [[1, 2], 'text', { value: 3 }, false, null, undefined, 0, failure];
for (var round = 0; round < 400; round++) {
    for (var i = 0; i < rows.length; i++) {
        expected = rows[i];
        dispatch({ value: expected, done: false });
        if (expected !== failure)
            dispatchClosure({ value: expected, done: false });
    }
}
if (visits !== 8800 || caught !== 400 || closed !== 6000)
    throw new Error('iterator events: ' + [visits, caught, closed]);

// Profiles pin the shapes of these short-lived records. Their prototype
// leads back to this realm. Debug builds also assert a clean GC at teardown.
function readPair(p) { return p.left + p.right; }
for (var j = 0; j < 500; j++) {
    var record = Object.create(readPair.prototype);
    record.left = j;
    record.right = j + 1;
    if (readPair(record) !== 2 * j + 1) throw new Error('bad profiled read');
}
console.log('iterator: ok');
