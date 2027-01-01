// The strings and comments below contain syntax a text replacement would eat.
type Amount = number;
function simpleSquare(x: Amount): number { return x * x }
function simpleFee(x: number, discount: boolean) {
    const charge = x * 2;
    return discount ? charge - 1 : charge;
}
function simpleLabel(prefix: string, count: bigint): string {
    return prefix + count;
}
const simpleInput = simpleFee(5, true);
const simpleValue: number = simpleSquare(simpleInput);
const simpleText = simpleLabel("kind: number /* literal */ ", 5n);
