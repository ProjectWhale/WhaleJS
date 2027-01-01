// A direct eval can observe a live binding captured by another closure.
function update(n) {
    "use strict";
    let total = n;
    const read = () => total;
    eval("total += 2; var privateToEval = 99");
    total *= eval(...["1 + 2"]);
    if (typeof privateToEval !== "undefined" || read() !== total)
        throw Error("wrong scope");
    try {
        eval("total++; throw Error('handled')");
    } catch (error) {
        if (error.message !== "handled")
            throw error;
    }
    return read();
}

function replaced(eval, n) {
    let calls = 0;
    const a = eval(n, ++calls);
    const b = eval(...[n, ++calls]);
    if (calls !== 2) throw Error("argument evaluated twice");
    return a + b;
}

function weighted(x, y) { return x * y; }

for (let i = 0; i < 500; i++) {
    if (update(i) !== (i + 2) * 3 + 1 || replaced(weighted, i) !== i * 3)
        throw Error("eval regression at " + i);
}
console.log("eval semantics: ok");
