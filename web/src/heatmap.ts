// Liquidity heatmap: time runs left to right, price bottom to top, and the colour of each
// cell is how much size was resting at that price at that moment. Trades are drawn on top
// as bubbles sized by volume, coloured by which side was the aggressor.
//
// Everything vertical is in "rows": one row is r.binSize dollars (a cent for the Nasdaq
// replay, a few dollars for bitcoin), so the same code draws both.
import { binOf, lowerBound, type Replay } from "./tfr";

// ink -> indigo -> teal -> amber -> white. Brightness rises steadily so small and large
// size stay distinguishable, and the hue shift keeps mid-size walls readable.
const STOPS: [number, [number, number, number]][] = [
  [0, [18, 23, 28]],
  [36, [28, 38, 78]],
  [96, [26, 118, 134]],
  [168, [226, 176, 74]],
  [235, [255, 244, 220]],
  [255, [255, 255, 255]],
];

function buildLut(): Uint32Array {
  const lut = new Uint32Array(256);
  for (let v = 0; v < 256; v++) {
    let i = 0;
    while (i < STOPS.length - 2 && v > STOPS[i + 1][0]) i++;
    const [a, ca] = STOPS[i];
    const [b, cb] = STOPS[i + 1];
    const t = Math.min(1, Math.max(0, (v - a) / (b - a)));
    const c = ca.map((x, k) => Math.round(x + (cb[k] - x) * t));
    lut[v] = (255 << 24) | (c[2] << 16) | (c[1] << 8) | c[0]; // ABGR for ImageData on little-endian
  }
  return lut;
}

export interface View {
  nowMs: number;
  spanMs: number; // how much history is on screen
  rLo: number; // rows
  rHi: number;
  // play page only
  fair?: Float64Array; // draw this per-frame value as a dashed line
  orders?: { side: 0 | 1; price: number; qty: number }[];
  mine?: (print: number) => boolean; // ring the player's own trades
}

export class Heatmap {
  private ctx: CanvasRenderingContext2D;
  private buf = document.createElement("canvas");
  private bctx = this.buf.getContext("2d")!;
  private img: ImageData | null = null;
  private ramp = buildLut();
  private lut = this.ramp;
  private bigTrade = 1000;
  dpr = 1;

  // margins for the price labels (right) and times (bottom), in CSS pixels, so labels
  // never sit on top of the heat
  static readonly GUTTER_R = 68;
  static readonly GUTTER_B = 24;

  constructor(private canvas: HTMLCanvasElement) {
    this.ctx = canvas.getContext("2d")!;
  }

  resize() {
    this.dpr = Math.min(window.devicePixelRatio || 1, 2);
    const w = Math.round(this.canvas.clientWidth * this.dpr);
    const h = Math.round(this.canvas.clientHeight * this.dpr);
    if (this.canvas.width !== w || this.canvas.height !== h) {
      this.canvas.width = w;
      this.canvas.height = h;
    }
    // the heat layer is smooth by nature, so it renders at half resolution and scales up
    const bw = Math.max(1, Math.ceil((w - Heatmap.GUTTER_R * this.dpr) / 2));
    const bh = Math.max(1, Math.ceil((h - Heatmap.GUTTER_B * this.dpr) / 2));
    if (this.buf.width !== bw || this.buf.height !== bh) {
      this.buf.width = bw;
      this.buf.height = bh;
      this.img = this.bctx.createImageData(bw, bh);
    }
  }

  /**
   * Scale colour and bubble size to this market. A $20 stock with a deep book and a $160
   * stock with a thin one would otherwise land on opposite ends of the same ramp, so the
   * median resting level sits mid-ramp and the top percent of walls reach the bright end.
   */
  calibrate(r: Replay) {
    const hist = new Float64Array(256);
    const n = r.frames * r.window;
    const stride = Math.max(1, Math.floor(n / 200_000));
    for (let i = 0; i < n; i += stride) hist[r.bins[i]]++;
    let total = 0;
    for (let v = 1; v < 256; v++) total += hist[v];
    if (!total) return;
    const pct = (p: number) => {
      for (let v = 1, acc = 0; v < 256; v++) {
        acc += hist[v];
        if (acc >= total * p) return v;
      }
      return 255;
    };
    const p50 = pct(0.5);
    // never squeeze the bright end onto a narrow band of sizes: with a few seconds of data
    // the percentiles sit close together and everything would come out amber
    const p99 = Math.max(p50 + 48, pct(0.99));
    // and trust the estimate only as it builds up: until there are enough samples, blend
    // toward the plain ramp (about 25 seconds of a bitcoin book to get all the way)
    const w = Math.min(1, total / 20_000);
    // piecewise linear: the median level stays dim (64 on the ramp) so that only real
    // walls light up; the top percent reaches 235
    this.lut = new Uint32Array(256);
    for (let v = 1; v < 256; v++) {
      const cal = v <= p50 ? (v / p50) * 64 : 64 + ((v - p50) / (p99 - p50)) * 171;
      const m = w * cal + (1 - w) * v;
      this.lut[v] = this.ramp[Math.max(1, Math.min(255, Math.round(m)))];
    }
    this.lut[0] = this.ramp[0];

    const q = Array.from(r.pQty.subarray(0, r.nPrints)).sort((a, b) => a - b);
    if (q.length) this.bigTrade = q[Math.floor(q.length * 0.9)] || 1;
  }

  /** Row range that keeps the touch comfortably inside the visible window. */
  fitRows(r: Replay, nowMs: number, spanMs: number): [number, number] {
    let lo = Infinity;
    let hi = -Infinity;
    const f0 = Math.max(0, Math.floor((nowMs - spanMs) / r.stepMs));
    const f1 = Math.min(r.frames - 1, Math.floor(nowMs / r.stepMs));
    for (let f = f0; f <= f1; f++) {
      if (r.bid[f]) lo = Math.min(lo, binOf(r, r.bid[f]));
      if (r.ask[f]) hi = Math.max(hi, binOf(r, r.ask[f]));
    }
    if (!isFinite(lo) || !isFinite(hi)) return [0, 1];
    const pad = Math.max(8, (hi - lo) * 0.35);
    return [lo - pad, hi + pad];
  }

  draw(r: Replay, v: View) {
    const { canvas, ctx } = this;
    const CW = canvas.width;
    const CH = canvas.height;
    const W = CW - Heatmap.GUTTER_R * this.dpr; // the plot
    const H = CH - Heatmap.GUTTER_B * this.dpr;
    const img = this.img!;
    const px = new Uint32Array(img.data.buffer);
    const bw = this.buf.width;
    const bh = this.buf.height;
    const t0 = v.nowMs - v.spanMs;
    const span = v.rHi - v.rLo;
    const win = r.window;
    const bg = this.lut[0];

    for (let x = 0; x < bw; x++) {
      const t = t0 + ((x + 0.5) / bw) * v.spanMs;
      const f = Math.floor(t / r.stepMs);
      if (t < 0 || f >= r.frames || t > v.nowMs) {
        for (let y = 0; y < bh; y++) px[y * bw + x] = bg;
        continue;
      }
      const lo = r.lo[f];
      const base = f * win;
      for (let y = 0; y < bh; y++) {
        const bin = Math.floor(v.rHi - ((y + 0.5) / bh) * span) - lo;
        px[y * bw + x] = bin >= 0 && bin < win ? this.lut[r.bins[base + bin]] : bg;
      }
    }
    this.bctx.putImageData(img, 0, 0);
    ctx.fillStyle = "#12171c";
    ctx.fillRect(0, 0, CW, CH);
    ctx.imageSmoothingEnabled = true;
    ctx.drawImage(this.buf, 0, 0, W, H);
    // nothing in the plot spills into the label margins
    ctx.save();
    ctx.beginPath();
    ctx.rect(0, 0, W, H);
    ctx.clip();

    const X = (ms: number) => ((ms - t0) / v.spanMs) * W;
    const Y = (row: number) => ((v.rHi - row) / span) * H;

    // best bid and ask, as step lines
    for (const [arr, color] of [[r.bid, "#35c2a6"], [r.ask, "#f0705f"]] as const) {
      ctx.beginPath();
      ctx.strokeStyle = color;
      ctx.lineWidth = 1.5 * this.dpr;
      let started = false;
      const f0 = Math.max(0, Math.floor(t0 / r.stepMs));
      const f1 = Math.min(r.frames - 1, Math.floor(v.nowMs / r.stepMs));
      for (let f = f0; f <= f1; f++) {
        if (!arr[f]) continue;
        const x = X(f * r.stepMs);
        const y = Y(binOf(r, arr[f]));
        if (!started) {
          ctx.moveTo(x, y);
          started = true;
        } else {
          ctx.lineTo(x, y);
        }
        ctx.lineTo(X((f + 1) * r.stepMs), y);
      }
      ctx.stroke();
    }

    // trades
    let i = lowerBound(r.pt, r.nPrints, Math.max(0, t0));
    for (; i < r.nPrints && r.pt[i] <= v.nowMs; i++) {
      const x = X(r.pt[i]);
      const y = Y(binOf(r, r.pPrice[i]));
      if (r.pSide[i] === 2) {
        // the opening or closing auction: one huge print
        ctx.beginPath();
        ctx.arc(x, y, 26 * this.dpr, 0, Math.PI * 2);
        ctx.strokeStyle = "rgba(255,255,255,0.9)";
        ctx.lineWidth = 2 * this.dpr;
        ctx.stroke();
        continue;
      }
      // a typical large print for this market is about 5px across
      const rad = Math.min(18, Math.max(1.5, 2.5 * Math.sqrt(r.pQty[i] / this.bigTrade))) * this.dpr;
      ctx.beginPath();
      ctx.arc(x, y, rad, 0, Math.PI * 2);
      ctx.fillStyle = r.pSide[i] === 0 ? "rgba(53,194,166,0.55)" : "rgba(240,112,95,0.55)";
      ctx.fill();
      if (v.mine?.(i)) {
        ctx.strokeStyle = "#fff";
        ctx.lineWidth = 2 * this.dpr;
        ctx.beginPath();
        ctx.arc(x, y, rad + 3 * this.dpr, 0, Math.PI * 2);
        ctx.stroke();
      }
    }

    // the play page: the hidden fair value, once the round is over
    if (v.fair) {
      const d = this.dpr;
      ctx.strokeStyle = "#fff4dc";
      ctx.lineWidth = 2 * d;
      ctx.setLineDash([6 * d, 4 * d]);
      ctx.beginPath();
      const f0 = Math.max(0, Math.floor(t0 / r.stepMs));
      const f1 = Math.min(r.frames - 1, Math.floor(v.nowMs / r.stepMs));
      for (let f = f0; f <= f1; f++) {
        const x = X(f * r.stepMs);
        const y = Y(binOf(r, v.fair[f]));
        if (f === f0) ctx.moveTo(x, y);
        else ctx.lineTo(x, y);
      }
      ctx.stroke();
      ctx.setLineDash([]);
    }

    // the player's resting orders, as a tag at the right edge at their price
    for (const o of v.orders ?? []) {
      const d = this.dpr;
      const y = Y(binOf(r, o.price) + 0.5);
      ctx.fillStyle = o.side === 0 ? "#35c2a6" : "#f0705f";
      ctx.fillRect(W - 60 * d, y - 1 * d, 60 * d, 2 * d);
      ctx.font = `600 ${11 * d}px Barlow, system-ui, sans-serif`;
      ctx.textAlign = "right";
      ctx.textBaseline = "bottom";
      ctx.fillText(`you ${o.side === 0 ? "buy" : "sell"} ${o.qty}`, W - 4 * d, y - 3 * d);
    }

    // live: everything left of this line happened before the page connected
    if (r.joinNote && t0 < 0) {
      const x = X(0);
      const d = this.dpr;
      ctx.strokeStyle = "rgba(220,227,232,0.35)";
      ctx.setLineDash([3 * d, 4 * d]);
      ctx.beginPath();
      ctx.moveTo(x, 0);
      ctx.lineTo(x, H);
      ctx.stroke();
      ctx.setLineDash([]);
      ctx.fillStyle = "rgba(220,227,232,0.6)";
      ctx.font = `${12 * d}px Barlow, system-ui, sans-serif`;
      ctx.textAlign = "right";
      ctx.textBaseline = "middle";
      if (ctx.measureText(r.joinNote).width < x - 24 * d) ctx.fillText(r.joinNote, x - 12 * d, H / 2);
    }
    ctx.restore();

    this.axes(r, v, W, H, CW, CH, X, Y);
  }

  private axes(r: Replay, v: View, W: number, H: number, CW: number, CH: number,
               X: (ms: number) => number, Y: (row: number) => number) {
    const ctx = this.ctx;
    const d = this.dpr;
    ctx.font = `${11 * d}px Barlow, system-ui, sans-serif`;
    ctx.fillStyle = "rgba(220,227,232,0.72)";
    ctx.strokeStyle = "rgba(220,227,232,0.08)";
    ctx.lineWidth = 1;

    // price grid: pick a step that gives roughly 6-10 lines
    const span = v.rHi - v.rLo;
    const step = [1, 2, 5, 10, 20, 25, 50, 100, 200, 500, 1000].find((s) => span / s <= 10) ?? 2000;
    // whole dollars for wide rows (bitcoin), always cents otherwise
    const decimals = r.binSize >= 1 ? 0 : Math.max(2, -Math.floor(Math.log10(step * r.binSize) + 1e-9));
    const fmt = new Intl.NumberFormat("en-US", { minimumFractionDigits: decimals, maximumFractionDigits: decimals });
    ctx.textAlign = "right";
    ctx.textBaseline = "middle";
    for (let row = Math.ceil(v.rLo / step) * step; row <= v.rHi; row += step) {
      const y = Y(row);
      if (y < 6 * d || y > H - 6 * d) continue;
      ctx.beginPath();
      ctx.moveTo(0, y);
      ctx.lineTo(W, y);
      ctx.stroke();
      ctx.fillText(fmt.format(row * r.binSize), CW - 8 * d, y);
    }

    // time grid, aligned to the wall clock rather than to the start of the data
    const secs = [10, 30, 60, 120, 300, 600, 900, 1800, 3600].find((s) => v.spanMs / (s * 1000) <= 8) ?? 3600;
    const tStep = secs * 1000;
    const offset = r.clockBase % tStep;
    ctx.textAlign = "center";
    ctx.textBaseline = "bottom";
    for (let t = Math.ceil((v.nowMs - v.spanMs + offset) / tStep) * tStep - offset; t <= v.nowMs; t += tStep) {
      const x = X(t);
      if (x < 24 * d || x > W - 24 * d) continue;
      ctx.beginPath();
      ctx.moveTo(x, 0);
      ctx.lineTo(x, H);
      ctx.stroke();
      ctx.fillText(clock(r, t, secs < 60), x, CH - 6 * d);
    }
  }
}

/** ms since the start of the data -> wall-clock time, "10:42" or "10:42:07" */
export function clock(r: Replay, ms: number, seconds = false): string {
  const total = Math.floor((ms + r.clockBase) / 1000) % 86400;
  const h = Math.floor(total / 3600);
  const m = Math.floor((total / 60) % 60);
  const s = total % 60;
  const hm = `${h}:${String(m).padStart(2, "0")}`;
  return seconds ? `${hm}:${String(s).padStart(2, "0")}` : hm;
}
