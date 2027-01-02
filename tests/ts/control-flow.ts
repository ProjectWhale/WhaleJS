// Keep this file independent of host globals and an installed TS compiler.
function fib(n: number) {
    if (n < 2) return 1;
    return fib(n - 1) + fib(n - 2)
}

function capture(seed: number) {
    const store = { value: seed };
    function offset(delta: number) {
        function apply(scale: number) {
            store.value += delta * scale;
            return store;
        }
        return apply;
    }
    return offset;
}

function drive(limit: number) {
    const next = capture(0)(2);
    let sum: number = 0;
    outer: for (let i: number = 0; i < limit; i++) {
        switch (i % 3) {
        case 0: continue outer;
        case 1: sum += Math.abs(next(i).value); break;
        default: sum += Number(String(i));
        }
    }
    while (sum < 21) sum++;
    do { sum--; } while (sum > 25);
    try {
        if (sum === 20) throw sum;
        else return -1;
    } catch (e) {
        return Number(e) + 1;
    }
}

function plainAdd(arg, extra: any) { return arg + extra }
const mult = (x: number): number => x * 3;
function unpack({ n }: { n: number }): number { return n; }
const typedName = { type: "name: number", interface: true };
const text = `x: string ${typedName.interface ? typedName.type : ""}`;
const pattern = /name: number/;
const nothing = function (x) { return
    x;
};
const list = [1, 2, 3].map(n => mult(n));
const choose = true ? (mult) : fallback => fallback;
const flowResult = fib(10) === 89 && drive(4) === 21 && plainAdd(41, 1) === 42 &&
    list.join() === "3,6,9" && pattern.test(text) && nothing(1) === undefined &&
    choose(unpack({ n: 14 })) === 42;
