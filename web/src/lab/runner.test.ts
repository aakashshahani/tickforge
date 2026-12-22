// node --test: runs real bots through the real compiled engine.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { before, test } from "node:test";
import { TEMPLATES } from "./bots.ts";
import { BotError, POSITION_LIMIT, runMarket, SETS, summarize, type MarketResult } from "./runner.ts";
import type { SimModule } from "../wasm/sim.js";

let m: SimModule;
before(async () => {
  // the module is built for browsers and workers; give it the one global it looks for
  (globalThis as Record<string, unknown>).window ??= globalThis;
  m = await (await import("../wasm/sim.js")).default();
});

const MS = 60_000;
const run = (code: string, seed = 1, opts = {}) => runMarket(m, code, seed, { ms: MS, ...opts });
const template = (id: string) => TEMPLATES.find((t) => t.id === id)!.code;
const near = (a: number, b: number, tol = 1e-6) => assert.ok(Math.abs(a - b) < tol, `${a} is not ${b}`);

test("a bot that does nothing makes exactly nothing", () => {
  const { result: r } = run(template("nothing"));
  assert.deepEqual([r.pnl, r.volume, r.fills, r.rejected, r.worstDip], [0, 0, 0, 0, 0]);
});

test("the same bot on the same market gives the same result, even with Math.random", () => {
  const code = `function onTick(k, me) { if (Math.random() < 0.1) Math.random() < 0.5 ? me.buy(100) : me.sell(100); }`;
  const a = run(code, 7).result;
  assert.ok(a.fills > 10);
  assert.deepEqual(run(code, 7).result, a);
  assert.notDeepEqual(run(code, 8).result, a);
});

test("two bots on one market face the same fair value", () => {
  const a = run(template("maker"), 3, { trace: true }).trace!;
  const b = run(template("momentum"), 3, { trace: true }).trace!;
  assert.deepEqual(a.fair, b.fair);
  assert.notDeepEqual(a.mid, b.mid); // the market does react to them
});

test("P&L is rebuilt exactly from the fills", () => {
  for (const id of ["maker", "imbalance", "momentum"]) {
    const { result: r, trace } = run(template(id), 5, { trace: true });
    let cash = 0;
    let position = 0;
    for (const f of trace!.fills) {
      const q = f.side === "buy" ? f.qty : -f.qty;
      position += q;
      cash -= q * f.price;
    }
    assert.equal(position, trace!.position.at(-1));
    near(cash + position * trace!.fair.at(-1)!, r.pnl);
    near(r.edge + r.holding, r.pnl);
    assert.equal(trace!.fills.length, r.fills);
  }
});

test("the position limit counts resting orders and can't be passed", () => {
  const code = `function onTick(k, me) { me.buy(900); me.bid(k.bid, 900); }`;
  const { result: r } = run(code);
  assert.ok(r.rejected > 0);
  assert.ok(r.maxPosition <= POSITION_LIMIT && r.maxPosition > POSITION_LIMIT - 900, String(r.maxPosition));
});

test("bad orders are refused, not passed to the engine", () => {
  const code = `let out = [];
  function onTick(k, me) {
    if (k.time) return;
    for (const q of [0, -100, 1.5, NaN, Infinity, "100", undefined]) out.push(me.buy(q), me.bid(k.bid, q));
    for (const p of [0, -1, NaN, Infinity, "x"]) out.push(me.bid(p, 100));
    console.log(out.some(Boolean));
  }`;
  const lines: string[] = [];
  const { result: r } = run(code, 1, { log: (l: string) => lines.push(l) });
  assert.deepEqual(lines, ["false"]);
  assert.equal(r.rejected, 19);
  assert.equal(r.volume, 0);
});

test("an order reports the shares ahead of it, and one can be cancelled by itself", () => {
  const code = `function onTick(k, me) {
    if (k.time) return;
    const waiting = k.bids[0][1];
    me.bid(k.bid, 100);
    me.bid(k.bid, 200);
    const [a, b] = me.orders;
    console.log(a.ahead === waiting, b.ahead === waiting + 100);
    me.cancel(a.id);
    console.log(me.orders.length, me.orders[0].ahead === waiting);
  }`;
  const lines: string[] = [];
  run(code, 2, { log: (l: string) => lines.push(l) });
  assert.deepEqual(lines, ["true true", "1 true"]);
});

test("a bot can't cancel anyone else's order", () => {
  const code = `function onTick(k, me) { for (let i = 1; i < 40; i++) me.cancel(2 * 2 ** 40 + i + k.time); me.cancel(NaN); }`;
  assert.deepEqual(run(code, 4, { trace: true }).trace!.mid, run(template("nothing"), 4, { trace: true }).trace!.mid);
});

test("a bot never trades with itself", () => {
  const code = `function onTick(k, me) { me.cancelAll(); me.offer(k.ask, 300); me.buy(300); }`;
  const { result: r, trace } = run(code, 6, { trace: true });
  assert.ok(r.fills > 0);
  // a trade with itself would show up as the bot being on one side only of a print it made twice
  const net = trace!.fills.reduce((s, f) => s + (f.side === "buy" ? f.qty : -f.qty), 0);
  assert.equal(net, trace!.position.at(-1));
});

test("variables start fresh in every market", () => {
  const code = `let calls = 0; function onTick(k, me) { if (k.time === 0) console.log(++calls); }`;
  const lines: string[] = [];
  for (const seed of [1, 2]) run(code, seed, { log: (l: string) => lines.push(l) });
  assert.deepEqual(lines, ["1", "1"]);
});

test("mistakes come back with the line they are on", () => {
  const at = (code: string) => {
    try {
      run(code);
    } catch (e) {
      assert.ok(e instanceof BotError);
      return e;
    }
    throw new Error("no error");
  };
  const e = at("const a = 1;\nfunction onTick(k, me) {\n  k.nothing.here;\n}");
  assert.equal(e.line, 3);
  assert.match(e.message, /nothing|undefined/);
  assert.match(at("function onTik() {}").message, /onTick/);
  assert.match(at("function onTick( {").message, /./);
});

test("Math.random is put back after a run, even one that fails", () => {
  const real = Math.random;
  assert.throws(() => run("function onTick() { throw new Error('x'); }"));
  assert.equal(Math.random, real);
});

test("logging is capped", () => {
  const lines: string[] = [];
  run("function onTick(k) { console.log('x'.repeat(9999)); }", 1, { log: (l: string) => lines.push(l) });
  assert.equal(lines.length, 100);
  assert.equal(lines[0].length, 500);
});

test("practice and exam share no market", () => {
  const { practice, exam } = SETS;
  assert.ok(practice.first + practice.count <= exam.first);
});

test("the interval matches a textbook case", () => {
  // t(0.975, 9) = 2.262; sd of 1..10 is 3.0277
  const s = summarize([1, 2, 3, 4, 5, 6, 7, 8, 9, 10]);
  near(s.mean, 5.5);
  near(s.high - s.mean, (2.262 * 3.02765) / Math.sqrt(10), 0.01);
});

test("every template runs, and none is refused an order it relies on", () => {
  for (const t of TEMPLATES) {
    const r: MarketResult = run(t.code, 9).result;
    assert.ok(Number.isFinite(r.pnl), t.id);
    if (t.id !== "nothing") assert.ok(r.fills > 0, `${t.id} never traded`);
    assert.equal(r.rejected, 0, t.id);
  }
});

test("the sim module on disk has the functions the lab calls", () => {
  const js = readFileSync(new URL("../wasm/sim.js", import.meta.url), "latin1");
  for (const f of ["_tf_init_paired", "_tf_step", "_tf_fair", "_tf_quote", "_tf_cancel"]) assert.ok(js.includes(f), f);
});
