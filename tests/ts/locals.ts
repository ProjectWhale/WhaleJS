// The same identifier can denote different slots in different owners.
type Price = { amount: number };
const line: Price = { amount: 21 };
const invoice = subtotal(line);
function subtotal(item: Price) {
    const line = item.amount * 2;
    const paid: boolean = line > 0;
    const label = paid ? "paid" : "open";
    let mixed: number | string = paid ? line : label;
    const dynamic: any = line;
    return line;
}
class Bill {
    constructor() { const privateToCtor = 1; }
    static { const privateToBlock = 2; }
    get balance() { const privateToGetter = 3; return privateToGetter; }
    render() {
        const formatted = String(invoice);
        return formatted;
    }
}
const fee = (value: number) => {
    const total = BigInt(value);
    return total;
};
function outer() {
    const active = true;
    function nested() {
        const active = "ok";
        return active;
    }
    return active && nested();
}

// None of these variables has a unique runtime mapping.
declare const ambient: number;
namespace Internal { export const field = true; }
[1].map(() => { const callback = "x"; return callback; });
function ambiguous(n: number) {
    const x = 1;
    { const x: any = ""; }
    { const n = "text"; }
    const { amount } = line;
    return n + x + amount;
}
class First { show(x: string) { const a = x; return a; } }
class Second { show() { const b = 1; return b; } }
class Third { print(x: number) { const c = x; return c; } }
class Fourth { "print"() { const d = 1; return d; } }
