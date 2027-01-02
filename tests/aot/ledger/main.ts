// Also valid ECMAScript so Node can independently compute the oracle.
import { rate, bucket, audit } from "./rates.mjs";

function ledger(seed) {
    let processed = 0;
    const pending = [];
    const accounts = new Map();
    function batch(day) {
        const scale = rate(seed + day);
        return function entry(id) {
            const record = { id, balance: seed + id, history: [] };
            const key = bucket(record);
            if (!accounts.has(key)) accounts.set(key, []);
            accounts.get(key).push(record);
            // Both the record and the callback escape their allocating scope.
            pending.push(function settle(offset) {
                try {
                    switch ((id + offset) % 4) {
                    case 0: return audit(record, scale * day);
                    case 1: return audit(record, -rate(id));
                    case 2: return audit(record, offset + scale);
                    default: return audit(record, Math.max(0, day - offset));
                    }
                } catch (error) {
                    if (!(error instanceof RangeError)) throw error;
                    record.history.push(error.message);
                    return record;
                } finally {
                    processed++;
                }
            });
        };
    }
    return {
        batch,
        close() {
            let balance = 0, reviews = 0, index = 0;
            while (index < pending.length) {
                const updated = pending[index](index % 19);
                index++;
                if (updated.history[0] === "review") { reviews++; continue; }
                balance += updated.balance;
            }
            let checksum = 0;
            for (const [key, rows] of accounts) {
                checksum ^= rows.reduce((sum, row) => Math.imul(sum, 31) + row.balance | 0, key);
            }
            return [processed, balance, reviews, checksum];
        }
    };
}

const book = ledger(73);
for (let day = 0; day < 80; day++) {
    const record = book.batch(day);
    for (let i = 0; i < 250; i++) record(day * 250 + i);
}
console.log(JSON.stringify(book.close()));
