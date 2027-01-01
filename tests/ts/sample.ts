enum Mode { Double = 2 }
namespace Billing {
    export class Line {
        constructor(public price: number) {}
        total() { return this.price * Mode.Double }
    }
}

type RequiredFields<T> = { [K in keyof T]-?: T[K] }
type Numeric<T> = T extends number ? T : never
type Price = RequiredFields<{ price?: number }>["price"]
function square(x: Numeric<Price | "other">) {
    return x * x
}
function coldSquare(x: number) { return x * x }
function tag<T extends string>(this: void, kind: T, enabled: boolean,
                               data: { value: T }, n: bigint) {
    return enabled ? data.value : kind + n
}
const increment = (n: 1 | 2, extra?: number) => n + (extra ?? 1)
function mix(n: number, x: number | string, y = true, ...rest: number[]) {
    return [n, x, y, rest]
}
function identity<T>(x: T) { return x }
function first() {
    function same(x: number) { return x }
    return same(1)
}
function second() {
    function same(x: string) { return x }
    return same("abc")
}

var total = square(new Billing.Line(3).total()) + increment(2)
