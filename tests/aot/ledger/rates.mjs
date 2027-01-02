export function rate(id) {
    return 1 + (Math.imul(id, 17) >>> 3) % 7;
}

export function bucket(record) {
    return record.id % 11;
}

export function audit(record, delta) {
    if (record.id % 101 === 0) throw new RangeError("review");
    record.history.push(delta);
    record.balance += delta;
    return record;
}
