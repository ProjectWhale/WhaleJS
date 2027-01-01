interface Charge {
    amount: number;
    total(rate: number): number;
}

class Line implements Charge {
    amount: number;
    label = "interface: string";
    constructor(amount: number) { this.amount = amount }
    update(value: number): void { this.amount = value }
    total(rate: number): number {
        const net = this.amount * rate;
        return net;
    }
}

type Order = { line: Charge, title: string };
function invoice(order: Order): number {
    const item: Charge = order.line;
    return item.total(2);
}
const title = "sale";
const receipt = { title, line: new Line(20), active: true };
receipt.line.update(21);
const billed = invoice(receipt);
const plain: { line: { amount: number } } = { line: { amount: 5 } };
plain.line.amount = billed;
const details = new Line(2).label;
const expanded = { row: { quantity: 42, unit: "piece" } };
const compact: { row: { quantity: number } } = expanded;
