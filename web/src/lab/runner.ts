// Runs a user's bot through simulated markets and works out how it did.
// No DOM here: the worker and the tests both use this file.
import type { SimModule } from "../wasm/sim.js";

export const TICK_MS = 100; // how often the bot is called, in market time
export const POSITION_LIMIT = 5000; // shares, long or short, counting resting orders
export const MAX_ORDERS = 40;
const MAX_LOG = 100;
// The lab's stock: fewer market makers than the Play page, quoting wider.
export const MAKERS = 2;
export const MAKER_HALF = 3;

/** Markets are numbered. Practice ones can be run as often as you like; the exam uses others,
 *  so a bot tuned until it looks good in practice still has to do it on markets it never saw. */
export const SETS = {
  practice: { first: 1, count: 40 },
  exam: { first: 10_001, count: 200 },
} as const;
export type SetName = keyof typeof SETS;
export const MARKET_MS = 5 * 60_000;

export interface RestingOrder { id: number; side: "buy" | "sell"; price: number; qty: number; ahead: number }
export interface MarketView {
  time: number; // ms since the bot started
  bid: number;
  ask: number;
  mid: number;
  bids: [number, number][]; // [price, shares], best first, up to ten
  asks: [number, number][];
  trades: { price: number; qty: number; side: "buy" | "sell" }[]; // since the last call; side is who crossed the spread
}
export interface Me {
  readonly position: number;
  readonly cash: number;
  readonly pnl: number; // marked at the mid
  readonly orders: RestingOrder[];
  buy(qty: number): boolean;
  sell(qty: number): boolean;
  bid(price: number, qty: number): boolean;
  offer(price: number, qty: number): boolean;
  cancel(id: number): void;
  cancelAll(): void;
}
export type Bot = (market: MarketView, me: Me) => void;

export interface MarketResult {
  seed: number;
  pnl: number; // marked at the fair value at the end
  edge: number; // of that, what the fills themselves won or lost against fair value
  holding: number; // and what the position then won or lost as fair value moved
  volume: number;
  fills: number;
  rejected: number;
  worstDip: number; // largest fall in P&L from an earlier high
  maxPosition: number;
}
export interface Trace { // one market, sampled once a second
  seed: number;
  mid: number[];
  fair: number[];
  position: number[];
  pnl: number[];
  fills: { t: number; price: number; qty: number; side: "buy" | "sell"; passive: boolean }[];
}

/** An error in the user's code, with the line in their source when the browser gives one. */
export class BotError extends Error {
  line?: number;
  constructor(message: string, line?: number) {
    super(message);
    this.line = line;
  }
}

/** The `new Function` wrapper adds two lines before the user's first. */
const WRAPPER_LINES = 2;
function lineOf(e: unknown): number | undefined {
  const m = /(?:<anonymous>|Function):(\d+):\d+/.exec(String((e as Error)?.stack ?? ""));
  const line = m ? Number(m[1]) - WRAPPER_LINES : 0;
  return line > 0 ? line : undefined;
}

/** Small seeded generator, so a bot that uses Math.random() gets the same numbers every run. */
function seeded(seed: number) {
  let a = seed >>> 0;
  return () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = a;
    t = Math.imul(t ^ (t >>> 15), t | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}

/** Turn source into a bot. Called once per market, so variables start fresh in each. */
export function compile(source: string, log: (...args: unknown[]) => void): Bot {
  let bot: unknown;
  try {
    const make = new Function("console", `${source}\n;return typeof onTick === "function" ? onTick : null;`);
    bot = make({ log, warn: log, error: log, info: log });
  } catch (e) {
    throw new BotError(String((e as Error).message ?? e), lineOf(e));
  }
  if (!bot) throw new BotError("Your code needs a function called onTick(market, me).");
  return bot as Bot;
}

export function runMarket(m: SimModule, source: string, seed: number, opts: {
  ms?: number; log?: (line: string) => void; trace?: boolean;
} = {}): { result: MarketResult; trace?: Trace } {
  const ms = opts.ms ?? MARKET_MS;
  let logged = 0;
  const log = (...args: unknown[]) => {
    if (!opts.log || logged >= MAX_LOG) return;
    logged++;
    opts.log(args.map((a) => (typeof a === "string" ? a : JSON.stringify(a) ?? String(a))).join(" ").slice(0, 500));
  };
  const realRandom = Math.random;
  Math.random = seeded(seed);
  try {
    return play(m, compile(source, log), seed, ms, opts.trace ?? false);
  } finally {
    Math.random = realRandom;
  }
}

function play(m: SimModule, bot: Bot, seed: number, ms: number, wantTrace: boolean) {
  m._tf_init_paired(seed, MAKERS, MAKER_HALF);
  const t0 = m._tf_now();
  const r: MarketResult = { seed, pnl: 0, edge: 0, holding: 0, volume: 0, fills: 0, rejected: 0, worstDip: 0, maxPosition: 0 };
  const trace: Trace = { seed, mid: [], fair: [], position: [], pnl: [], fills: [] };

  let position = 0;
  let cash = 0;
  let orders: RestingOrder[] = [];
  let trades: MarketView["trades"] = [];
  let mid = 0;
  let peak = 0;

  const refresh = () => {
    const n = m._tf_player_state();
    const p = m._tf_player() / 8;
    const o = m._tf_orders() / 8;
    position = m.HEAPF64[p];
    cash = m.HEAPF64[p + 1];
    orders = [];
    for (let k = 0; k < n; k++) {
      const at = o + 5 * k;
      orders.push({ side: m.HEAPF64[at] ? "sell" : "buy", price: m.HEAPF64[at + 1], qty: m.HEAPF64[at + 2], id: m.HEAPF64[at + 3], ahead: m.HEAPF64[at + 4] });
    }
  };
  const collect = (fair: number) => {
    for (;;) {
      const n = m._tf_take_prints();
      const p = m._tf_prints() / 8;
      for (let k = 0; k < n; k++) {
        const [t, price, qty, aggressor, maker, taker] = m.HEAPF64.subarray(p + 6 * k, p + 6 * k + 6);
        trades.push({ price, qty, side: aggressor ? "sell" : "buy" });
        if (maker !== 0 && taker !== 0) continue; // 0 is the bot
        const passive = maker === 0;
        const bought = passive ? aggressor === 1 : aggressor === 0;
        r.fills++;
        r.volume += qty;
        r.edge += (bought ? fair - price : price - fair) * qty;
        if (wantTrace) trace.fills.push({ t: t - t0, price, qty, side: bought ? "buy" : "sell", passive });
      }
      if (n < 4096) return;
    }
  };

  // Everything the bot can do. Quantities and prices are checked here, because the engine
  // would silently truncate a fraction or wrap a negative number.
  const allowed = (side: "buy" | "sell", qty: unknown, price?: unknown): boolean => {
    refresh();
    const resting = orders.reduce((s, o) => s + (o.side === side ? o.qty : 0), 0);
    const reach = (side === "buy" ? position : -position) + resting + (qty as number);
    const ok = Number.isInteger(qty) && (qty as number) > 0 && reach <= POSITION_LIMIT
      && (price === undefined || (Number.isFinite(price) && (price as number) >= 0.01 && (price as number) < 100_000 && orders.length < MAX_ORDERS));
    if (!ok) r.rejected++;
    return ok;
  };
  const send = (f: () => void) => {
    f();
    collect(m._tf_fair());
    refresh();
    return true;
  };
  const me: Me = {
    get position() { return position; },
    get cash() { return cash; },
    get pnl() { return cash + position * mid; },
    get orders() { return orders.map((o) => ({ ...o })); },
    buy: (qty) => allowed("buy", qty) && send(() => m._tf_market(0, qty)),
    sell: (qty) => allowed("sell", qty) && send(() => m._tf_market(1, qty)),
    bid: (price, qty) => allowed("buy", qty, price) && send(() => m._tf_limit(0, price, qty)),
    offer: (price, qty) => allowed("sell", qty, price) && send(() => m._tf_limit(1, price, qty)),
    cancel: (id) => void (orders.some((x) => x.id === id) && send(() => m._tf_cancel(id))),
    cancelAll: () => void send(() => m._tf_cancel_all()),
  };

  const levels = (at: number) => {
    const out: [number, number][] = [];
    for (let k = 0; k < 10; k++) {
      const price = m.HEAPF64[at + 2 * k];
      if (price) out.push([price, m.HEAPF64[at + 2 * k + 1]]);
    }
    return out;
  };

  for (let time = 0; time < ms; time += TICK_MS) {
    m._tf_quote();
    const book = m._tf_ladder() / 8;
    const bids = levels(book);
    const asks = levels(book + 20);
    refresh();
    if (bids.length && asks.length) {
      mid = (bids[0][0] + asks[0][0]) / 2;
      const seen = trades;
      trades = [];
      try {
        bot({ time, bid: bids[0][0], ask: asks[0][0], mid, bids, asks, trades: seen }, me);
      } catch (e) {
        throw new BotError(String((e as Error)?.message ?? e), lineOf(e));
      }
    }
    m._tf_step(TICK_MS);
    const fair = m._tf_fair();
    collect(fair);
    refresh();
    const pnl = cash + position * fair;
    peak = Math.max(peak, pnl);
    r.worstDip = Math.max(r.worstDip, peak - pnl);
    r.maxPosition = Math.max(r.maxPosition, Math.abs(position));
    if (wantTrace && (time + TICK_MS) % 1000 === 0) {
      trace.mid.push(mid);
      trace.fair.push(fair);
      trace.position.push(position);
      trace.pnl.push(pnl);
    }
  }
  r.pnl = cash + position * m._tf_fair();
  r.holding = r.pnl - r.edge;
  return { result: r, trace: wantTrace ? trace : undefined };
}

// ---- statistics ----

export interface Summary { n: number; mean: number; low: number; high: number }

/** Mean with a 95% confidence interval (Student's t, by the Cornish-Fisher expansion). */
export function summarize(xs: number[]): Summary {
  const n = xs.length;
  const mean = xs.reduce((a, b) => a + b, 0) / n;
  if (n < 2) return { n, mean, low: NaN, high: NaN };
  const sd = Math.sqrt(xs.reduce((a, x) => a + (x - mean) ** 2, 0) / (n - 1));
  const z = 1.959964;
  const v = n - 1;
  const t = z + (z ** 3 + z) / (4 * v) + (5 * z ** 5 + 16 * z ** 3 + 3 * z) / (96 * v * v);
  const half = (t * sd) / Math.sqrt(n);
  return { n, mean, low: mean - half, high: mean + half };
}
