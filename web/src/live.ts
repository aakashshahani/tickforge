// Live order book from Coinbase's public market data feed, rebuilt in the browser.
//
// The level2 channel sends the whole book once, then every change to a price level. We
// keep the book in two maps, sample it into the same frames the Nasdaq replay uses every
// 500 ms, and append each trade as it prints. Nothing goes through a server of ours.
//
// Coinbase's trade "side" names the resting order (checked against the book: SELL prints
// land at the ask), so the aggressor is the other side, the same convention as ITCH.
import type { Replay } from "./tfr";

const URL = "wss://advanced-trade-ws.coinbase.com";
const STEP_MS = 500;
const SUB_MS = 100; // the book is sampled this often and averaged into each frame
const WINDOW = 400;
const CAP_FRAMES = (3 * 3600 * 1000) / STEP_MS; // three hours, then the oldest half is dropped
const CAP_PRINTS = 600_000;
const SILENT_MS = 15_000; // the heartbeats channel sends something every second

export type Status = "connecting" | "live" | "reconnecting";

/** 1, 2, 2.5 or 5 times a power of ten, at least `x` */
function niceStep(x: number): number {
  const p = 10 ** Math.floor(Math.log10(x));
  for (const m of [1, 2, 2.5, 5, 10]) if (m * p >= x) return m * p;
  return 10 * p;
}

export class LiveFeed {
  readonly r: Replay;
  /** wall-clock ms at t = 0 of the replay */
  epoch = Date.now();
  status: Status = "connecting";
  onStatus?: (s: Status) => void;
  /** called when old data is dropped and every time shifts back by `ms` */
  onShift?: (ms: number) => void;

  private bids = new Map<number, number>();
  private asks = new Map<number, number>();
  private ws: WebSocket | null = null;
  private timer = 0;
  private reconnectTimer = 0;
  private ready = false;
  private closed = false;
  private retry = 1000;
  private lastMessage = 0;
  // Resting size per absolute row, summed over the samples since the last frame. Crypto
  // quotes flicker in and out many times a second; averaging shows the size that stays.
  private acc = new Map<number, number>();
  private accN = 0;

  readonly product: string;

  constructor(product: string) {
    this.product = product;
    const unit = product.split("-")[0];
    const now = new Date(this.epoch);
    this.r = {
      symbol: product,
      venue: "Coinbase, live",
      live: true,
      joinNote: "You joined here. The book before this moment isn't public.",
      stepMs: STEP_MS,
      window: WINDOW,
      pxScale: 1,
      binSize: 0, // set from the first mid price
      sizeUnit: unit,
      clockBase: ((now.getHours() * 60 + now.getMinutes()) * 60 + now.getSeconds()) * 1000 + now.getMilliseconds(),
      frames: 0,
      bid: new Float64Array(CAP_FRAMES),
      ask: new Float64Array(CAP_FRAMES),
      lo: new Int32Array(CAP_FRAMES),
      bins: new Uint8Array(CAP_FRAMES * WINDOW),
      ladder: new Float64Array(CAP_FRAMES * 40),
      nPrints: 0,
      pt: new Float64Array(CAP_PRINTS),
      pPrice: new Float64Array(CAP_PRINTS),
      pQty: new Float64Array(CAP_PRINTS),
      pSide: new Uint8Array(CAP_PRINTS),
      cumVol: new Float64Array(CAP_PRINTS + 1),
    };
  }

  /** resolves once the first snapshot has arrived and a frame exists */
  start(): Promise<void> {
    this.connect();
    this.timer = window.setInterval(() => {
      this.dropSilent();
      this.accumulate();
      this.sample();
    }, SUB_MS);
    return new Promise((resolve) => {
      const check = () => (this.r.frames > 0 ? resolve() : setTimeout(check, 50));
      check();
    });
  }

  stop() {
    this.closed = true;
    clearInterval(this.timer);
    clearTimeout(this.reconnectTimer); // stopped while waiting to reconnect: don't
    this.ws?.close();
    this.ws = null;
  }

  private setStatus(s: Status) {
    this.status = s;
    this.onStatus?.(s);
  }

  private connect() {
    if (this.closed) return;
    const ws = new WebSocket(URL);
    this.ws = ws;
    this.lastMessage = performance.now();
    ws.onopen = () => {
      this.retry = 1000;
      for (const channel of ["level2", "market_trades", "heartbeats"]) {
        ws.send(JSON.stringify({ type: "subscribe", product_ids: [this.product], channel }));
      }
    };
    ws.onmessage = (e) => {
      this.lastMessage = performance.now();
      let m: unknown;
      try {
        m = JSON.parse(e.data);
      } catch {
        return; // not JSON: nothing this page can use
      }
      if (m && typeof m === "object") this.handle(m);
    };
    ws.onclose = () => this.lost();
  }

  private lost() {
    this.ws = null;
    if (this.closed) return;
    // the book is stale until the next snapshot, so stop sampling it
    this.ready = false;
    this.setStatus("reconnecting");
    this.reconnectTimer = window.setTimeout(() => this.connect(), this.retry);
    this.retry = Math.min(this.retry * 2, 30_000);
  }

  /** A connection can die without closing (sleep, a change of network). The page would go on
   *  drawing the last book as if it were live, so silence counts as a disconnect. */
  private dropSilent() {
    const ws = this.ws;
    if (!ws || performance.now() - this.lastMessage < SILENT_MS) return;
    ws.onopen = ws.onmessage = ws.onclose = null; // its close may take minutes to arrive
    ws.close();
    this.lost();
  }

  private handle(m: any) {
    if (!Array.isArray(m.events)) return;
    if (m.channel === "l2_data") {
      for (const ev of m.events) {
        if (!Array.isArray(ev?.updates)) continue;
        if (ev.type === "snapshot") {
          this.bids.clear();
          this.asks.clear();
        }
        for (const u of ev.updates) {
          const price = +u?.price_level;
          const qty = +u?.new_quantity;
          if (!(price > 0 && qty >= 0)) continue; // unreadable: skip it, keep the rest
          const book = u.side === "bid" ? this.bids : this.asks;
          if (qty > 0) book.set(price, qty);
          else book.delete(price);
        }
        if (ev.type === "snapshot") {
          this.ready = true;
          this.setStatus("live");
        }
      }
    } else if (m.channel === "market_trades") {
      const r = this.r;
      const t = Date.now() - this.epoch;
      for (const ev of m.events) {
        if (ev?.type !== "update" || !Array.isArray(ev.trades)) continue; // the snapshot is trades from before we joined
        // a batch arrives newest first
        for (let k = ev.trades.length - 1; k >= 0; k--) {
          const tr = ev.trades[k];
          if (r.nPrints >= CAP_PRINTS) return;
          if (!(+tr?.price > 0 && +tr?.size > 0)) continue;
          const i = r.nPrints++;
          r.pt[i] = t;
          r.pPrice[i] = +tr.price;
          r.pQty[i] = +tr.size;
          r.pSide[i] = tr.side === "SELL" ? 0 : 1;
          r.cumVol[i + 1] = r.cumVol[i] + r.pQty[i];
        }
      }
    }
  }

  private accumulate() {
    const r = this.r;
    if (!this.ready || !this.bids.size || !this.asks.size || !r.binSize) return;
    let bb = 0;
    let ba = Infinity;
    for (const p of this.bids.keys()) if (p > bb) bb = p;
    for (const p of this.asks.keys()) if (p < ba) ba = p;
    const midRow = Math.floor((bb + ba) / 2 / r.binSize);
    for (const book of [this.bids, this.asks]) {
      for (const [p, q] of book) {
        const row = Math.floor(p / r.binSize);
        if (Math.abs(row - midRow) > WINDOW) continue;
        this.acc.set(row, (this.acc.get(row) ?? 0) + p * q);
      }
    }
    this.accN++;
  }

  /** Write frames up to the current time from the book as it stands. */
  private sample() {
    if (!this.ready || !this.bids.size || !this.asks.size) return;
    const r = this.r;
    let due = this.dueFrames();
    if (due <= r.frames) return;
    if (due > CAP_FRAMES) {
      // dropping shifts the epoch, so what is due has to be worked out again; a tab asleep
      // for longer than the whole window drops everything it had
      this.dropOldest(due - CAP_FRAMES);
      due = this.dueFrames();
    }

    let bb = 0;
    let ba = Infinity;
    for (const p of this.bids.keys()) if (p > bb) bb = p;
    for (const p of this.asks.keys()) if (p < ba) ba = p;
    const mid = (bb + ba) / 2;
    // a row is about a fifth of a basis point ($1 for bitcoin), rounded to a readable step
    if (!r.binSize) r.binSize = Math.max(0.01, niceStep(mid * 2e-5));
    const lo = Math.floor(mid / r.binSize) - WINDOW / 2;

    // Crypto books are full of dust (0.0002 BTC at every cent), so both the heat rows and
    // the ladder group levels into rows, the way trading screens do: bids round down,
    // asks round up.
    const notional = new Float64Array(WINDOW);
    const bidRows = new Float64Array(WINDOW);
    const askRows = new Float64Array(WINDOW);
    for (const [p, q] of this.bids) {
      const row = Math.floor(p / r.binSize) - lo;
      if (row < 0 || row >= WINDOW) continue;
      notional[row] += p * q;
      bidRows[row] += q;
    }
    for (const [p, q] of this.asks) {
      const row = Math.floor(p / r.binSize) - lo;
      if (row < 0 || row >= WINDOW) continue;
      notional[row] += p * q;
      askRows[row] += q;
    }
    // heat: the average over this frame's samples (the ladder stays exact and current)
    if (this.accN) {
      for (let k = 0; k < WINDOW; k++) notional[k] = (this.acc.get(k + lo) ?? 0) / this.accN;
      this.acc.clear();
      this.accN = 0;
    }
    const row = new Uint8Array(WINDOW);
    for (let k = 0; k < WINDOW; k++) {
      const v = Math.log2(1 + notional[k] / 1000) * 24;
      row[k] = v > 255 ? 255 : v;
    }
    const lad = new Float64Array(40);
    for (let row = Math.floor(bb / r.binSize) - lo, k = 0; row >= 0 && k < 10; row--) {
      if (!bidRows[row]) continue;
      lad[2 * k] = (row + lo) * r.binSize;
      lad[2 * k + 1] = bidRows[row];
      k++;
    }
    for (let row = Math.floor(ba / r.binSize) - lo, k = 0; row < WINDOW && k < 10; row++) {
      if (!askRows[row]) continue;
      lad[20 + 2 * k] = (row + lo + 1) * r.binSize;
      lad[21 + 2 * k] = askRows[row];
      k++;
    }

    // fill every frame that is due (normally one; more if the tab was in the background)
    for (let f = r.frames; f < due; f++) {
      r.bid[f] = bb;
      r.ask[f] = ba;
      r.lo[f] = lo;
      r.bins.set(row, f * WINDOW);
      r.ladder!.set(lad, f * 40);
    }
    r.frames = due;
  }

  private dueFrames(): number {
    return Math.floor((Date.now() - this.epoch) / STEP_MS) + 1;
  }

  /** Forget the older half of the recording (or at least `atLeast` frames, which may be
   *  more than it holds) so a tab left open keeps working. */
  private dropOldest(atLeast = 0) {
    const r = this.r;
    const drop = Math.max(Math.floor(r.frames / 2), atLeast);
    const ms = drop * STEP_MS;
    const keep = Math.max(r.frames - drop, 0);
    if (keep) {
      r.bins.copyWithin(0, drop * WINDOW, r.frames * WINDOW);
      for (const a of [r.bid, r.ask, r.lo]) a.copyWithin(0, drop, r.frames);
      r.ladder!.copyWithin(0, drop * 40, r.frames * 40);
    }
    r.frames = keep;

    let k = 0;
    while (k < r.nPrints && r.pt[k] < ms) k++;
    const n = r.nPrints - k;
    for (const a of [r.pPrice, r.pQty, r.pSide]) a.copyWithin(0, k, r.nPrints);
    for (let i = 0; i < n; i++) {
      r.pt[i] = r.pt[i + k] - ms;
      r.cumVol[i + 1] = r.cumVol[i] + r.pQty[i];
    }
    r.nPrints = n;
    this.epoch += ms;
    r.clockBase = (r.clockBase + ms) % 86_400_000;
    this.onShift?.(ms);
  }
}
