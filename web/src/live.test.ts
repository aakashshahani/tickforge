import assert from "node:assert/strict";
import { mock, test } from "node:test";
import { LiveFeed } from "./live.ts";

class FakeSocket {
  static all: FakeSocket[] = [];
  onopen: (() => void) | null = null;
  onmessage: ((e: { data: string }) => void) | null = null;
  onclose: (() => void) | null = null;
  sent: string[] = [];
  constructor() { FakeSocket.all.push(this); }
  send(s: string) { this.sent.push(s); }
  close() { /* a dead connection: no close event ever comes */ }
  say(m: unknown) { this.onmessage?.({ data: typeof m === "string" ? m : JSON.stringify(m) }); }
}
const update = (side: string, price: unknown, qty: unknown) => ({ side, price_level: price, new_quantity: qty });
const book = (type: string, updates: unknown[]) => ({ channel: "l2_data", events: [{ type, updates }] });
const SNAPSHOT = book("snapshot", [update("bid", "100", "1"), update("offer", "101", "1")]);

function start() {
  FakeSocket.all = [];
  mock.timers.reset();
  mock.timers.enable({ apis: ["setInterval", "setTimeout", "Date"], now: 1_000_000 });
  let now = 0;
  mock.method(performance, "now", () => now);
  Object.assign(globalThis, { window: globalThis, WebSocket: FakeSocket });
  const feed = new LiveFeed("BTC-USD");
  void feed.start();
  FakeSocket.all[0].onopen?.();
  const wait = (ms: number) => { for (let t = 0; t < ms; t += 100) { now += 100; mock.timers.tick(100); } };
  return { feed, wait };
}

test("a connection that goes silent is replaced, not shown as live", () => {
  const { feed, wait } = start();
  FakeSocket.all[0].say(SNAPSHOT);
  wait(2_000);
  assert.equal(feed.status, "live");
  const frames = feed.r.frames;
  assert.ok(frames > 0);
  wait(14_000);
  assert.equal(feed.status, "reconnecting");
  wait(2_000);
  assert.equal(FakeSocket.all.length, 2);
  FakeSocket.all[1].say(SNAPSHOT);
  assert.equal(feed.status, "live");
  feed.stop();
});

test("heartbeats alone keep a quiet market connected", () => {
  const { feed, wait } = start();
  FakeSocket.all[0].say(SNAPSHOT);
  for (let k = 0; k < 40; k++) { wait(1_000); FakeSocket.all[0].say({ channel: "heartbeats", events: [{}] }); }
  assert.equal(FakeSocket.all.length, 1);
  assert.equal(feed.status, "live");
  feed.stop();
});

test("malformed messages change nothing", () => {
  const { feed, wait } = start();
  FakeSocket.all[0].say(SNAPSHOT);
  for (const m of ["not json", "null", "5", {}, { channel: "l2_data" }, { channel: "l2_data", events: [null, {}] },
    book("update", [null, {}, update("bid", "x", "1"), update("bid", "200", "x"), update("bid", "-5", "1")]),
    { channel: "market_trades", events: [{ type: "update", trades: [null, {}, { price: "x", size: "1", side: "BUY" }] }] }]) {
    FakeSocket.all[0].say(m);
  }
  wait(2_000);
  const r = feed.r;
  assert.equal(feed.status, "live");
  assert.equal(r.nPrints, 0);
  assert.deepEqual([r.bid[r.frames - 1], r.ask[r.frames - 1]], [100, 101]);
  feed.stop();
});
