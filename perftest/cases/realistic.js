/* The shape an application's own code has, not a synthetic loop.
 *
 * Every perftest case up to now was a single hot loop. That measures the
 * numeric core well and says nothing about the part of a real program that
 * surrounds it: a module-level counter, a closure that captures state, an
 * object that is read field by field, a small array of records walked with
 * `.length`, and a string built from pieces. Those are the constructs that
 * decide whether a real script compiles at all, because one of them the
 * generator cannot lower takes the whole function with it.
 *
 * The measured part is still a loop, so the number is comparable: what changes
 * is what surrounds it and what it touches each iteration.
 */

/* module state: the top-level `var`s a real entry point always has */
var total = 0;
var ops = 0;

/* a closure over that state - the counter every UI component keeps */
function makeAccumulator(scale) {
    return function (x) {
        total = total + x * scale;
        ops = ops + 1;
        return total;
    };
}

/* a record, read by field name in a loop */
function makePoint(x, y) {
    return { x: x, y: y };
}

/* walk an array of records with .length / [i] / .field */
function sumPoints(points) {
    var s = 0;
    for (var i = 0; i < points.length; i++) {
        var p = points[i];
        s = s + p.x + p.y;
    }
    return s;
}

/* build a key from pieces, the shape a render loop repeats */
function keyOf(i, kind) {
    return kind + ":" + (i & 15);
}

var acc = makeAccumulator(2);
var pts = [];
for (var k = 0; k < 8; k++) pts[k] = makePoint(k, k + 1);

acc(1);
sumPoints(pts);
keyOf(0, "n");

var t0 = Date.now();
var check = 0;
for (var r = 0; r < 20000; r++) {
    check = acc(r & 7);
    check = check + sumPoints(pts);
    check = check + keyOf(r, "n").length;
}
var ms = Date.now() - t0;
console.log("WHALE_BENCH realistic ms=" + ms + " check=" + check);
