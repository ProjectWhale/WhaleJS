'use strict';

// Like the property copy inside jit-big-frame. Exercise both arms with
// non-numeric descriptors and count every conversion of the original key.
function copyProperty(target, key, value) {
    return (key = key + '') in target
        ? Object.defineProperty(target, key, {
            value, enumerable: true, writable: true, configurable: true
        })
        : target[key] = value, target;
}

var conversions = 0, traps = 0;
var key = { [Symbol.toPrimitive]() { conversions++; return 'p'; } };
var values = [{}, true, false, null, undefined, 0, 1.25, 'text', Symbol('s')];
for (var i = 0; i < 500; i++) {
    var dest = {};
    var value = values[i % values.length];
    if (copyProperty(dest, key, value) !== dest || dest.p !== value)
        throw new Error('new property ' + i);
    value = values[(i + 1) % values.length];
    if (copyProperty(dest, key, value) !== dest || dest.p !== value)
        throw new Error('existing property ' + i);
}
if (conversions !== 1000) throw new Error('key conversions ' + conversions);

// A throw while computing the key, setting a property or calling the
// descriptor helper must leave the frame without replaying earlier work.
var marker = {};
var badKey = { [Symbol.toPrimitive]() { traps++; throw marker; } };
var badTarget = new Proxy({}, { set() { traps++; throw marker; } });
var frozen = Object.freeze({ p: 0 });
for (var j = 0; j < 200; j++) {
    try {
        copyProperty({}, badKey, 1);
        throw new Error('missing key error');
    } catch (err) {
        if (err !== marker) throw err;
    }
    try {
        copyProperty(badTarget, key, 2);
        throw new Error('missing setter error');
    } catch (err) {
        if (err !== marker) throw err;
    }
    try {
        copyProperty(frozen, key, 3);
        throw new Error('missing descriptor error');
    } catch (err) {
        if (!(err instanceof TypeError)) throw err;
    }
}
if (traps !== 400 || conversions !== 1400)
    throw new Error('replayed write ' + [traps, conversions]);

// The assignment result may itself be undefined. Keep the thrown value
// when a local handler intercepts the write.
function write(target, key, value) {
    try {
        return target[key] = value;
    } catch (err) {
        return err;
    }
}
var name = Symbol('property');
var asSymbol = { [Symbol.toPrimitive]() { conversions++; return name; } };
for (var n = 0; n < 500; n++) {
    var obj = {};
    var item = values[n % values.length];
    if (write(obj, asSymbol, item) !== item || obj[name] !== item)
        throw new Error('assignment result ' + n);
    if (write(badTarget, asSymbol, item) !== marker)
        throw new Error('local catch ' + n);
}
if (traps !== 900 || conversions !== 2400)
    throw new Error('replayed assignment ' + [traps, conversions]);
console.log('iterator properties: ok');
