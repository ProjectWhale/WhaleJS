#!/usr/bin/env node
/*
 * perftest - run the scenarios in cases/ under every engine found on PATH.
 *
 *   node perftest/main.js                     all cases, all engines
 *   node perftest/main.js fib arith locals    only these cases
 *   node perftest/main.js --engines=node,qjs  only these engines
 *   node perftest/main.js --repeat=3          best of 3 runs per cell
 *   node perftest/main.js --list              list the cases
 *   node perftest/main.js --json              machine-readable output
 *
 * Engines are plain command names resolved through PATH, so nothing here
 * depends on where a binary happens to live. An engine that is not installed
 * is reported as missing and skipped rather than failing the run.
 *
 * Each case must print one line:
 *
 *   WHALE_BENCH <name> ms=<milliseconds> check=<value>
 *
 * `check` is the correctness gate: it has to come out identical under every
 * engine that runs the case.
 */
'use strict';

const { spawnSync } = require('child_process');
const fs = require('fs');
const path = require('path');

const CASES_DIR = path.join(__dirname, 'cases');
const CNATIVE_DIR = path.join(__dirname, 'c_native');
const CBIN_DIR = path.join(__dirname, '..', 'temp', 'cbench');
const ALL_ENGINES = ['node', 'qjs', 'whalejs'];
const DEFAULT_TIMEOUT = 300; /* seconds */
const C_OPTS = ['O0', 'O1', 'O2'];

/* The native ceiling. For each case with a c_native/<case>.c, compile it at
   -O0/-O1/-O2 and expose it as an engine column. Without this there is nothing to
   compare the JIT's time against: "already at the C ceiling" and "the codegen is
   doing extra work" look the same when every reference is another interpreter.

   Returns a Map from engine name to binary path. A case with no equivalent C is
   simply absent, and shows as `--` rather than a made-up number. */
function buildCNative() {
    const map = new Map();

    if (!fs.existsSync(CNATIVE_DIR))
        return map;
    fs.mkdirSync(CBIN_DIR, { recursive: true });

    for (const f of fs.readdirSync(CNATIVE_DIR)) {
        if (!f.endsWith('.c'))
            continue;
        const name = f.slice(0, -2);

        for (const o of C_OPTS) {
            const exe = path.join(CBIN_DIR,
                `${name}-${o}${process.platform === 'win32' ? '.exe' : ''}`);
            const src = path.join(CNATIVE_DIR, f);

            /* Rebuild only when the source is newer, so a run does not pay for
               three compiles per case every time. */
            if (fs.existsSync(exe) && fs.statSync(exe).mtimeMs >= fs.statSync(src).mtimeMs)
                { map.set(`c-${name}-${o}`, exe); continue; }

            const r = spawnSync('gcc', [`-${o}`, src, '-o', exe, '-lm'],
                                { stdio: 'ignore', windowsHide: true });
            if (!r.error && r.status === 0)
                map.set(`c-${name}-${o}`, exe);
            else
                process.stderr.write(`c-baseline: gcc -${o} ${f} failed - skipped\n`);
        }
    }
    return map;
}

function parseArgs(argv) {
    const opts = { cases: [], engines: ALL_ENGINES, repeat: 1, timeout: DEFAULT_TIMEOUT, json: false, list: false, c: false, enginesExplicit: false };

    for (const a of argv) {
        if (a === '--list') opts.list = true;
        else if (a === '--json') opts.json = true;
        else if (a === '--c') opts.c = true;
        else if (a.startsWith('--engines=')) {
            opts.engines = a.slice(10).split(',').map(s => s.trim()).filter(Boolean);
            opts.enginesExplicit = true;
        }
        else if (a.startsWith('--repeat=')) opts.repeat = Math.max(1, parseInt(a.slice(9), 10) || 1);
        else if (a.startsWith('--timeout=')) opts.timeout = Math.max(1, parseFloat(a.slice(10)) || DEFAULT_TIMEOUT);
        else if (a.startsWith('-')) throw new Error(`unknown option: ${a}`);
        else opts.cases.push(a);
    }
    return opts;
}

function listCases() {
    return fs.readdirSync(CASES_DIR)
        .filter(f => f.endsWith('.js'))
        .map(f => f.slice(0, -3))
        .sort();
}

/* Is this command runnable from PATH? */
function probe(cmd) {
    const r = spawnSync(cmd, ['-e', '0'], { stdio: 'ignore', windowsHide: true, timeout: 30000 });
    return !r.error && r.status === 0;
}

/* Run one case under one engine; returns {ms, check, entries} or {error}.

   `entries` is how many times the compiled code was actually entered, when the
   engine can say so. It is not decoration: a case that calls the same function
   with the same argument in a loop can have most of those calls folded into one,
   and then it reports the time of a fraction of the work with a correct check
   value and nothing else to show for it. perftest/cases/object.js did exactly
   that - 20 calls, 1 entry, and a time 20x too good that was then compared
   against objfields.js, which really does run all twenty. */
function run(cmd, file, timeoutSeconds) {
    const env = { ...process.env };
    const wantEntries = /whalejs|qjs/.test(path.basename(cmd)) && !cmd.includes('c-');

    if (wantEntries) env.WHALE_ENTER_COUNT = '1';
    /* Measure throughput, not the memo cache. The JIT memoises a compiled
       function whose result depends only on its arguments, so `fib(26)` twenty
       times runs the body once and answers the other nineteen from a table -
       a correct check value with a time that says nothing about the code. The
       cases are written as "call the same function N times" on purpose (that
       is what a hot function looks like), so the switch has to come from here.
       `entries` would not reveal it: memo hits never enter the compiled code. */
    if (/whalejs|qjs/.test(path.basename(cmd)))
        env.WHALE_NO_MEMO = '1';

    const r = spawnSync(cmd, [file], {
        encoding: 'utf8',
        windowsHide: true,
        timeout: timeoutSeconds * 1000,
        maxBuffer: 16 * 1024 * 1024,
        env,
    });
    if (r.error) return { error: r.error.code === 'ETIMEDOUT' ? 'timeout' : String(r.error.message || r.error) };
    const out = `${r.stdout || ''}${r.stderr || ''}`;
    const m = out.match(/^WHALE_BENCH\s+(\S+)\s+ms=(\d+)\s+check=(\S+)/m);
    if (!m) return { error: `no result line (exit ${r.status})` };
    const en = out.match(/^WHALE_ENTRIES n=(\d+)/m);
    return { ms: parseInt(m[2], 10), check: m[3], entries: en ? parseInt(en[1], 10) : undefined };
}

function pad(s, n) {
    s = String(s);
    return s.length >= n ? s : s + ' '.repeat(n - s.length);
}

function main() {
    const opts = parseArgs(process.argv.slice(2));
    const available = listCases();
    const cnative = opts.c ? buildCNative() : new Map();

    if (opts.list) {
        process.stdout.write(available.join('\n') + '\n');
        return;
    }

    const wanted = opts.cases.length ? opts.cases : available;
    const unknown = wanted.filter(c => !available.includes(c));
    if (unknown.length) {
        process.stderr.write(`unknown case(s): ${unknown.join(', ')}\n`);
        process.stderr.write(`available: ${available.join(' ')}\n`);
        process.exitCode = 2;
        return;
    }

    const engines = opts.engines.filter(e => {
        if (cnative.has(e)) return true;      /* a built C baseline */
        if (probe(e)) return true;
        process.stderr.write(`engine '${e}' not found on PATH - skipped\n`);
        /* An engine named on the command line is a requirement, not a wish:
           `--engines=node,whalejs` in CI must fail when whalejs is missing
           instead of quietly grading node against itself. Engines that came
           from the default list are still skipped - qjs is not installed
           everywhere. */
        if (opts.enginesExplicit)
            process.exitCode = 4;
        return false;
    });
    /* A C baseline belongs to one case only, so it is added to that case's column
       list rather than to the shared one. */
    for (const e of cnative.keys())
        if (!engines.includes(e))
            engines.push(e);
    if (!engines.length) {
        process.stderr.write('no engines available\n');
        process.exitCode = 3;
        return;
    }

    const results = {}; /* results[case][engine] = {ms, check} | {error} */
    for (const c of wanted) {
        results[c] = {};
        for (const e of engines) {
            /* A case with no equivalent C has no cell for that column; leaving it
               empty keeps the table rectangular and avoids inventing a number. */
            if (e.startsWith('c-') && !e.startsWith(`c-${c}-`))
                continue;
            const file = path.join(CASES_DIR, `${c}.js`);
            /* A C binary ignores the argument: it has its own loop and prints the
               same result line. */
            const cmd = cnative.has(e) ? cnative.get(e) : e;
            let best = null;

            for (let i = 0; i < opts.repeat; i++) {
                const r = run(cmd, file, opts.timeout);
                if (r.error) { best = r; break; }
                if (!best || r.ms < best.ms) best = r;
            }
            results[c][e] = best;
        }
    }

    if (opts.json) {
        process.stdout.write(JSON.stringify({ engines, cases: wanted, results }, null, 2) + '\n');
    } else {
        /* Wide enough for the longest case name as well as the engine columns - the case
       column is the one that grows, and a long name like immutable_update used to
       push every engine column out of line. */
    const w = Math.max(12,
        ...engines.map(e => e.length + 2),
        ...wanted.map(c => c.length + 2));
        process.stdout.write(pad('case', w) + engines.map(e => pad(e, 12)).join('') + pad('entries', 10) + '\n');
        process.stdout.write('-'.repeat(w + 12 * engines.length + 10) + '\n');
        for (const c of wanted) {
            const cells = engines.map(e => {
                const r = results[c][e];

                if (!r) return pad('--', 12);
                return pad(r.error ? `-- ${r.error}` : `${r.ms} ms`, 12);
            });
            /* How many times whalejs actually entered compiled code. Read it against
               the case's own call count: bitops calls its function once, so `1` is
               what it should be, while a case written as `for (r < 20) f(n)` that
               shows `1` had nineteen of those calls folded away - the milliseconds
               are then for one pass, not twenty, and are not comparable with the
               other columns. */
            const ent = results[c].whalejs && results[c].whalejs.entries;
            const entCell = ent === undefined ? '' : String(ent);

            process.stdout.write(pad(c, w) + cells.join('') + pad(entCell, 10) + '\n');
        }
    }

    /* correctness gate: every case must produce a result under every engine that
       ran it, and the checksums must agree across engines. A cell that errored
       (timeout, no result line, non-zero exit) used to be dropped by the
       `.filter(v => v !== undefined)` below, so a case that only failed under
       one engine passed the gate with nothing to compare - which is exactly the
       failure a gate is supposed to catch. */
    let failed = false;
    for (const c of wanted) {
        const errs = engines.filter(e => results[c][e] && results[c][e].error)
            .map(e => `${e}: ${results[c][e].error}`);
        if (errs.length) {
            process.stderr.write(`CASE ERROR ${c}: ${errs.join('; ')}\n`);
            failed = true;
        }
        const vals = engines.map(e => (results[c][e] || {}).check).filter(v => v !== undefined);
        if (vals.length > 1 && new Set(vals).size > 1) {
            process.stderr.write(`CHECK MISMATCH ${c}: ` + engines.map(e => `${e}=${(results[c][e] || {}).check ?? '-'}`).join(' ') + '\n');
            failed = true;
        }
    }
    if (failed) process.exitCode = 1;
}

try {
    main();
} catch (e) {
    process.stderr.write(`perftest: ${e.message}\n`);
    process.exitCode = 1;
}
