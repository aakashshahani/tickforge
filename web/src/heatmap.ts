// Liquidity heatmap: time runs left to right, price bottom to top, and the colour of each
// cell is how much size was resting at that price at that moment. Trades are drawn on top
// as bubbles sized by volume, coloured by which side was the aggressor.
import type { Replay } from "./tfr";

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

export const BUY = "#35c2a6";
export const SELL = "#f0705f";

export interface View {
  nowMs: number;
  spanMs: number; // how much history is on screen
  pLo: number; // cents
  pHi: number;
}

export class Heatmap {
  private ctx: CanvasRenderingContext2D;
  private buf = document.createElement("canvas");
  private bctx = this.buf.getContext("2d")!;
  private img: ImageData | null = null;
  private lut = buildLut();
  dpr = 1;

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
    const bw = Math.max(1, Math.ceil(w / 2));
    const bh = Math.max(1, Math.ceil(h / 2));
    if (this.buf.width !== bw || this.buf.height !== bh) {
      this.buf.width = bw;
      this.buf.height = bh;
      this.img = this.bctx.createImageData(bw, bh);
    }
  }

  /** Price range (cents) that keeps the touch comfortably inside the visible window. */
  fitPrices(r: Replay, nowMs: number, spanMs: number): [number, number] {
    let lo = Infinity;
    let hi = -Infinity;
    const f0 = Math.max(0, Math.floor((nowMs - spanMs) / r.stepMs));
    const f1 = Math.min(r.frames - 1, Math.floor(nowMs / r.stepMs));
    for (let f = f0; f <= f1; f++) {
      if (r.bid[f]) lo = Math.min(lo, r.bid[f] / 100);
      if (r.ask[f]) hi = Math.max(hi, r.ask[f] / 100);
    }
    if (!isFinite(lo) || !isFinite(hi)) return [0, 1];
    const pad = Math.max(8, (hi - lo) * 0.35);
    return [lo - pad, hi + pad];
  }

  draw(r: Replay, v: View) {
    const { canvas, ctx } = this;
    const W = canvas.width;
    const H = canvas.height;
    const img = this.img!;
    const px = new Uint32Array(img.data.buffer);
    const bw = this.buf.width;
    const bh = this.buf.height;
    const t0 = v.nowMs - v.spanMs;
    const span = v.pHi - v.pLo;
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
        const bin = Math.floor(v.pHi - ((y + 0.5) / bh) * span) - lo;
        px[y * bw + x] = bin >= 0 && bin < win ? this.lut[r.bins[base + bin]] : bg;
      }
    }
    this.bctx.putImageData(img, 0, 0);
    ctx.imageSmoothingEnabled = true;
    ctx.drawImage(this.buf, 0, 0, W, H);

    const X = (ms: number) => ((ms - t0) / v.spanMs) * W;
    const Y = (cents: number) => ((v.pHi - cents) / span) * H;

    // best bid and ask, as step lines
    for (const [arr, color] of [[r.bid, BUY], [r.ask, SELL]] as const) {
      ctx.beginPath();
      ctx.strokeStyle = color;
      ctx.lineWidth = 1.5 * this.dpr;
      let started = false;
      const f0 = Math.max(0, Math.floor(t0 / r.stepMs));
      const f1 = Math.min(r.frames - 1, Math.floor(v.nowMs / r.stepMs));
      for (let f = f0; f <= f1; f++) {
        if (!arr[f]) continue;
        const x = X(f * r.stepMs);
        const y = Y(arr[f] / 100);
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
    let i = lowerBound(r.pt, Math.max(0, t0));
    for (; i < r.pt.length && r.pt[i] <= v.nowMs; i++) {
      const x = X(r.pt[i]);
      const y = Y(r.pPrice[i] / 100);
      if (r.pSide[i] === 2) {
        // the opening or closing auction: one huge print
        ctx.beginPath();
        ctx.arc(x, y, 26 * this.dpr, 0, Math.PI * 2);
        ctx.strokeStyle = "rgba(255,255,255,0.9)";
        ctx.lineWidth = 2 * this.dpr;
        ctx.stroke();
        continue;
      }
      const rad = Math.min(22, Math.max(1.6, Math.sqrt(r.pQty[i]) / 5)) * this.dpr;
      ctx.beginPath();
      ctx.arc(x, y, rad, 0, Math.PI * 2);
      ctx.fillStyle = r.pSide[i] === 0 ? "rgba(53,194,166,0.55)" : "rgba(240,112,95,0.55)";
      ctx.fill();
    }

    this.axes(v, W, H, X, Y);
  }

  private axes(v: View, W: number, H: number, X: (ms: number) => number, Y: (c: number) => number) {
    const ctx = this.ctx;
    const d = this.dpr;
    ctx.font = `${11 * d}px Barlow, system-ui, sans-serif`;
    ctx.fillStyle = "rgba(220,227,232,0.72)";
    ctx.strokeStyle = "rgba(220,227,232,0.08)";
    ctx.lineWidth = 1;

    // price grid: pick a step that gives roughly 6-10 lines
    const span = v.pHi - v.pLo;
    const step = [1, 2, 5, 10, 20, 25, 50, 100, 200, 500].find((s) => span / s <= 10) ?? 1000;
    ctx.textAlign = "right";
    ctx.textBaseline = "middle";
    for (let c = Math.ceil(v.pLo / step) * step; c <= v.pHi; c += step) {
      const y = Y(c);
      ctx.beginPath();
      ctx.moveTo(0, y);
      ctx.lineTo(W - 56 * d, y);
      ctx.stroke();
      ctx.fillText((c / 100).toFixed(2), W - 8 * d, y);
    }

    // time grid every 1, 2, 5, 10 or 30 minutes
    const minutes = [1, 2, 5, 10, 15, 30, 60].find((m) => v.spanMs / (m * 60_000) <= 8) ?? 60;
    const tStep = minutes * 60_000;
    ctx.textAlign = "center";
    ctx.textBaseline = "bottom";
    for (let t = Math.ceil((v.nowMs - v.spanMs) / tStep) * tStep; t <= v.nowMs; t += tStep) {
      const x = X(t);
      ctx.beginPath();
      ctx.moveTo(x, 0);
      ctx.lineTo(x, H - 20 * d);
      ctx.stroke();
      ctx.fillText(clock(t), x, H - 6 * d);
    }
  }
}

export function lowerBound(a: Uint32Array, v: number): number {
  let lo = 0;
  let hi = a.length;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (a[mid] < v) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

/** ms since 9:30 -> "10:42" (the session starts at 9:30 Eastern) */
export function clock(ms: number, seconds = false): string {
  const total = Math.floor(ms / 1000) + 9 * 3600 + 30 * 60;
  const h = Math.floor(total / 3600);
  const m = Math.floor((total / 60) % 60);
  const s = total % 60;
  const hm = `${h}:${String(m).padStart(2, "0")}`;
  return seconds ? `${hm}:${String(s).padStart(2, "0")}` : hm;
}
