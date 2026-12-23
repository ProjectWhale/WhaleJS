/* A compiled function whose generated C frame is a page or more.

   `gfunc_epilog` (src/tcc/x86_64-gen.c) does not emit the usual
   `push %rbp; mov %rsp,%rbp; sub $v,%rsp` for such a frame - it emits
   `mov $v,%eax; call __chkstk; nop` and nothing else. So `__chkstk` has to BE
   the prologue: set rbp to the new frame base, put the caller's rbp at [rbp]
   for `leave`, and move rsp `v` bytes down. A probe-only version left rbp on
   the caller's frame, so every local AND every parameter home slot of the
   compiled body landed in the caller's stack.

   WhaleNode report #7 (`_loop`, Babel's for-of closure) is exactly that: the
   core text carries `double _wsv[184]` plus the `_wsc` cache struct, a
   4144-byte frame, and it overwrote the wrapper's `whale_self` slot. Reading a
   closure slot then answered garbage and `JS_WhaleVarRefGetObj` dereferenced
   `0xffffffffffffffff`.

   The shape below is the report's minimal repro, kept verbatim in structure:
   `_createForOfIteratorHelper`, two nested try/finally loops over
   `Object.keys`, a `_loop` closure, and
   `Object.assign(props, _defineProperty({}, prop, val))`. The control
   experiments in the report put the threshold at 11 property copies - that is
   where the frame crosses the page. `runRoles` is called several times with a
   fresh `roles` each round so the call count passes the JIT threshold and the
   compiled body is actually exercised. */

function _defineProperty(e, r, t) { return (r = r + "") in e ? Object.defineProperty(e, r, { value: t, enumerable: !0, configurable: !0, writable: !0 }) : e[r] = t, e; }
function _createForOfIteratorHelper(r, e) { var t = r[Symbol.iterator] || r["@@iterator"]; if (!t) { throw new TypeError("x"); } var o, a = !0, u = !1; return { s: function s() { t = t.call(r); }, n: function n() { var r = t.next(); return a = r.done, r; }, e: function e(r) { u = !0, o = r; }, f: function f() { try { a || null == t.return || t.return(); } finally { if (u) throw o; } } }; }
function _slicedToArray(r, e) { return r; }

function eq(what, got, want)
{
    if (got !== want) {
        console.log("FAIL: " + what + ": got " + got + ", want " + want);
        throw new Error("mismatch: " + what);
    }
}

/* One round: build `roles`, then run the Babel-shaped forEach whose inner
   `_loop` is the function under test. Returns the merged props of `roles[0]`. */
function runRoles()
{
    var roles = [
        ['r0', { superClass: [['a'], ['b'], ['a']], props: { p: 0 } }],
        ['r1', { superClass: [['a'], ['b'], ['a']], props: { p: 1 } }],
    ];
    roles.push(['a', { superClass: [['b', 'c']], props: { x: 1 } }]);
    roles.push(['b', { superClass: [['a']], props: { y: 2 } }]);
    roles.push(['c', { superClass: [['a']], props: { z: 3 } }]);

    roles.forEach(function (_ref) {
        var roleDefinition = _ref[1];
        var _iterator = _createForOfIteratorHelper(roleDefinition.superClass), _step;
        try {
            for (_iterator.s(); !(_step = _iterator.n()).done;) {
                var superClassIter = _step.value;
                var _iterator2 = _createForOfIteratorHelper(superClassIter), _step2;
                try {
                    var _loop = function _loop() {
                        var superClassName = _step2.value;
                        var superClassRoleTuple = roles.find(function (_ref3) {
                            var _ref4 = _slicedToArray(_ref3, 1), name = _ref4[0];
                            return name === superClassName;
                        });
                        if (superClassRoleTuple) {
                            var superClassDefinition = superClassRoleTuple[1];
                            for (var _i = 0, _Object$keys = Object.keys(superClassDefinition.props); _i < _Object$keys.length; _i++) {
                                var prop = _Object$keys[_i];
                                if (!Object.prototype.hasOwnProperty.call(roleDefinition.props, prop)) {
                                    Object.assign(roleDefinition.props, _defineProperty({}, prop, superClassDefinition.props[prop]));
                                }
                            }
                        }
                    };
                    for (_iterator2.s(); !(_step2 = _iterator2.n()).done;) { _loop(); }
                } catch (err) { _iterator2.e(err); } finally { _iterator2.f(); }
            }
        } catch (err) { _iterator.e(err); } finally { _iterator.f(); }
    });
    return roles[0][1].props;
}

/* The report's expected result: r0 starts with { p: 0 }, inherits x from a and
   y from b (a's superClass is ['b','c'], so y arrives via a; z from c is not
   reached because c's superClass is ['a'] and a already has p, x, y). */
var last;
for (var round = 0; round < 12; round++)
    last = runRoles();

eq("merged props", JSON.stringify(last), '{"p":0,"x":1,"y":2}');

/* The same shape with more superClass entries: the report's control
   experiments showed 10 entries do not crash and 11 do, which is exactly where
   the frame crosses 4096 bytes. Both must now answer correctly. */
function runMany(n)
{
    var roles = [['r0', { superClass: [], props: { p: 0 } }]];
    var i, list = [];

    for (i = 0; i < n; i++)
        list.push('a');
    roles[0][1].superClass = [list];
    roles.push(['a', { superClass: [], props: { x: 1 } }]);

    roles.forEach(function (_ref) {
        var roleDefinition = _ref[1];
        var _iterator = _createForOfIteratorHelper(roleDefinition.superClass), _step;
        try {
            for (_iterator.s(); !(_step = _iterator.n()).done;) {
                var superClassIter = _step.value;
                var _iterator2 = _createForOfIteratorHelper(superClassIter), _step2;
                try {
                    var _loop = function _loop() {
                        var superClassName = _step2.value;
                        var superClassRoleTuple = roles.find(function (_ref3) {
                            var _ref4 = _slicedToArray(_ref3, 1), name = _ref4[0];
                            return name === superClassName;
                        });
                        if (superClassRoleTuple) {
                            var superClassDefinition = superClassRoleTuple[1];
                            for (var _i = 0, _Object$keys = Object.keys(superClassDefinition.props); _i < _Object$keys.length; _i++) {
                                var prop = _Object$keys[_i];
                                if (!Object.prototype.hasOwnProperty.call(roleDefinition.props, prop)) {
                                    Object.assign(roleDefinition.props, _defineProperty({}, prop, superClassDefinition.props[prop]));
                                }
                            }
                        }
                    };
                    for (_iterator2.s(); !(_step2 = _iterator2.n()).done;) { _loop(); }
                } catch (err) { _iterator2.e(err); } finally { _iterator2.f(); }
            }
        } catch (err) { _iterator.e(err); } finally { _iterator.f(); }
    });
    return roles[0][1].props;
}

var many10, many11;
for (var r2 = 0; r2 < 12; r2++) {
    many10 = runMany(10);
    many11 = runMany(11);
}
eq("runMany(10)", JSON.stringify(many10), '{"p":0,"x":1}');
eq("runMany(11)", JSON.stringify(many11), '{"p":0,"x":1}');

console.log("ok");
