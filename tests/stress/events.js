"use strict";

// A batch API may return an array or a cursor. A caller that stops at a
// sentinel must close the cursor, including when a rejected row preceded it.
class Cursor {
    constructor(rows, metrics) {
        this.rows = rows;
        this.metrics = metrics;
        this.offset = 0;
    }
    [Symbol.iterator]() { return this; }
    next() {
        const done = this.offset >= this.rows.length;
        return { done, value: done ? undefined : this.rows[this.offset++] };
    }
    return() {
        this.metrics.closed++;
        return { done: true };
    }
}

function request(page) {
    const rows = [];
    for (let i = 0; i < 64; ++i) {
        const id = page * 64 + i;
        const items = [id % 43, (id * 3) % 71, id & 15];
        const row = { id, account: id % 37, items };
        if (id % 7 === 0) row.discount = { amount: 3 };
        if (id % 11 === 0) row.refund = true;
        if (id % 53 === 0) row.items = null;
        rows.push(row);
    }
    rows.push(null);
    return JSON.stringify(rows);
}

function amount(event) {
    if (!Array.isArray(event.items)) throw new TypeError("items");
    const sum = event.items.reduce((acc, item) => acc + item, 0);
    const net = sum - (event.discount?.amount ?? 0);
    return event.refund ? -net : net;
}

function ledger() {
    const balances = new Map();
    const metrics = { accepted: 0, rejected: 0, visited: 0, closed: 0 };
    function ingest(rows) {
        for (const row of rows) {
            if (row === null) break;
            try {
                const change = amount(row);
                const previous = balances.get(row.account) ?? 0;
                balances.set(row.account, previous + change);
                metrics.accepted++;
            } catch (err) {
                if (!(err instanceof TypeError) || err.message !== "items") throw err;
                metrics.rejected++;
            } finally {
                metrics.visited++;
            }
        }
    }
    function digest() {
        let checksum = 0;
        for (const [account, balance] of balances)
            checksum += (account + 1) * balance;
        return checksum;
    }
    return { metrics, ingest, digest };
}

const state = ledger();
const checkpoints = [];
for (let page = 0; page < 1024; ++page) {
    const rows = JSON.parse(request(page));
    state.ingest(page % 2 ? new Cursor(rows, state.metrics) : rows);
    if ((page + 1) % 128 === 0) checkpoints.push(state.digest());
}
if (state.metrics.visited !== 65536 || state.metrics.closed !== 512 ||
    state.metrics.accepted + state.metrics.rejected !== state.metrics.visited)
    throw new Error("event replay or skipped cleanup: " + JSON.stringify(state.metrics));

// A one-shot stream cannot be restarted on a late numeric guard miss.
// A feed may switch from counting pieces to appending unit labels.
function streamReader() {
    let source;
    function consume() {
        let total = 0;
        for (const value of source) total += value;
        return total;
    }
    return function read(stream) {
        source = stream;
        return consume();
    };
}
function* labeled() { yield 1; yield "x"; yield 2; }
const read = streamReader();
for (let i = 0; i < 512; i++) {
    if (read([1, 2, 3]) !== 6) throw new Error("bad numeric stream");
}
const label = read(labeled());
if (label !== "1x2") throw new Error("lost iterator prefix: " + label);
console.log(JSON.stringify({ ...state.metrics, checkpoints, label }));
