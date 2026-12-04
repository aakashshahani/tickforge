// Drives the bot market (C++ compiled to WebAssembly) at wall-clock speed and records it
// into the same Replay the heatmap draws for live and recorded markets.
import type { Replay } from "./tfr";
import createModule, { type SimModule } from "./wasm/sim.js";

const STEP_MS = 250;
const WINDOW = 200;
const CAP_FRAMES = (20 * 60 * 1000) / STEP_MS; // a round is a few minutes; this is plenty
const CAP_PRINTS = 400_000;

export enum Kind {
  Player,
  MarketMaker,
  Noise,
  Momentum,
  Informed,
}

export const KIND_NAMES = ["You", "Market makers", "Noise traders", "Momentum traders", "Informed trader"];

export interface SimReplay extends Replay {
  fair: Float64Array; // the hidden fair value at each frame
  pMaker: Uint8Array; // Kind of the resting side of each trade
  pTaker: Uint8Array;
}

export interface PlayerState {
  position: number;
  cash: number;
  pnl: number;
  volume: number;
  orders: { side: 0 | 1; price: number; qty: number }[];
}

export class SimFeed {
  r: SimReplay;
  private m!: SimModule;
  private t0 = 0; // sim time at frame 0
  private simNow = 0;
  private nextFrame = 0;

  constructor() {
    const now = new Date();
    this.r = {
      symbol: "TICK",
      venue: "Simulated market",
      live: true,
      stepMs: STEP_MS,
      window: WINDOW,
      pxScale: 1,
      binSize: 0.01,
      sizeUnit: "shares",
      clockBase: ((now.getHours() * 60 + now.getMinutes()) * 60 + now.getSeconds()) * 1000,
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
      fair: new Float64Array(CAP_FRAMES),
      pMaker: new Uint8Array(CAP_PRINTS),
      pTaker: new Uint8Array(CAP_PRINTS),
    };
  }

  async start(seed: number) {
    this.m = await createModule();
    this.m._tf_init(seed);
    this.t0 = this.simNow = this.m._tf_now();
    this.nextFrame = this.simNow;
    this.sample();
    this.advance(30_000); // half a minute of history, so the chart opens full
  }

  /** Elapsed sim time in ms since the round started. */
  get elapsed() {
    return this.simNow - this.t0;
  }

  /** Run the market forward by `ms` of its own time, sampling a frame every step. */
  advance(ms: number) {
    const target = this.simNow + ms;
    while (this.nextFrame <= target && this.r.frames < CAP_FRAMES) {
      const d = Math.round(this.nextFrame - this.simNow);
      if (d > 0) this.m._tf_advance(d);
      this.simNow = this.nextFrame;
      this.sample();
    }
    const rest = Math.round(target - this.simNow);
    if (rest > 0 && this.r.frames < CAP_FRAMES) {
      this.m._tf_advance(rest);
      this.simNow = target;
      this.takePrints();
    }
  }

  private sample() {
    const { m, r } = this;
    m._tf_frame();
    const f = r.frames;
    const head = m._tf_head() / 8;
    r.bid[f] = m.HEAPF64[head];
    r.ask[f] = m.HEAPF64[head + 1];
    r.lo[f] = m.HEAPF64[head + 2];
    r.fair[f] = m.HEAPF64[head + 3];
    r.bins.set(m.HEAPU8.subarray(m._tf_rows(), m._tf_rows() + WINDOW), f * WINDOW);
    r.ladder!.set(m.HEAPF64.subarray(m._tf_ladder() / 8, m._tf_ladder() / 8 + 40), f * 40);
    r.frames = f + 1;
    this.nextFrame += STEP_MS;
    this.takePrints();
  }

  private takePrints() {
    const { m, r } = this;
    for (;;) {
      const n = m._tf_take_prints();
      const p = m._tf_prints() / 8;
      for (let k = 0; k < n && r.nPrints < CAP_PRINTS; k++) {
        const i = r.nPrints++;
        const o = p + 6 * k;
        r.pt[i] = m.HEAPF64[o] - this.t0;
        r.pPrice[i] = m.HEAPF64[o + 1];
        r.pQty[i] = m.HEAPF64[o + 2];
        r.pSide[i] = m.HEAPF64[o + 3];
        r.pMaker[i] = m.HEAPF64[o + 4];
        r.pTaker[i] = m.HEAPF64[o + 5];
        r.cumVol[i + 1] = r.cumVol[i] + r.pQty[i];
      }
      if (n < 4096) break;
    }
  }

  // ---- the player's desk ----
  buyMarket(qty: number) {
    this.m._tf_market(0, qty);
    this.takePrints();
  }
  sellMarket(qty: number) {
    this.m._tf_market(1, qty);
    this.takePrints();
  }
  limit(side: 0 | 1, price: number, qty: number) {
    this.m._tf_limit(side, price, qty);
    this.takePrints();
  }
  cancelAll() {
    this.m._tf_cancel_all();
  }

  player(): PlayerState {
    const m = this.m;
    const n = m._tf_player_state();
    const p = m._tf_player() / 8;
    const o = m._tf_orders() / 8;
    const orders: PlayerState["orders"] = [];
    for (let k = 0; k < n; k++) {
      orders.push({ side: m.HEAPF64[o + 3 * k] as 0 | 1, price: m.HEAPF64[o + 3 * k + 1], qty: m.HEAPF64[o + 3 * k + 2] });
    }
    return { position: m.HEAPF64[p], cash: m.HEAPF64[p + 1], pnl: m.HEAPF64[p + 2], volume: m.HEAPF64[p + 3], orders };
  }

  /** P&L (at fair value), volume and head count for each kind of trader. */
  scoreboard() {
    const m = this.m;
    m._tf_scoreboard();
    const b = m._tf_board() / 8;
    return KIND_NAMES.map((name, k) => ({
      kind: k as Kind,
      name,
      pnl: m.HEAPF64[b + 3 * k],
      volume: m.HEAPF64[b + 3 * k + 1],
      count: m.HEAPF64[b + 3 * k + 2],
    }));
  }

  fairNow() {
    return this.r.fair[Math.max(0, this.r.frames - 1)];
  }
}
