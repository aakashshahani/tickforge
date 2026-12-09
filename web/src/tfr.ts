// The terminal draws a Replay: book frames sampled at a fixed step plus every trade.
// It comes from one of two places:
//   - a file written by `itch_replay --export` (a recorded Nasdaq session), read here
//   - a live exchange feed, filled in as it arrives (see live.ts)
//
// File layout, all little-endian:
//   header  u32 magic "TFR1", version, window (price rows), step_ms, frames, prints
//           char[8] symbol, u64 session start (ns since midnight)
//   frames  u32 t_ms, u32 best_bid, u32 best_ask, i32 lowest row, u8[window],
//           then (version 2) the exact top 10 levels per side: bids then asks, u32 price + u32 size
//   prints  u32 t_ms, u32 price, u32 qty, u8 side (0 buy aggressor, 1 sell, 2 auction)
//
// File prices are in 1/10,000 of a dollar, rows are whole cents, and each row byte is
// resting size on a log scale: lots = 2^(v / 24) - 1.

type Num = Uint32Array | Float64Array;

export interface Replay {
  symbol: string;
  venue: string;
  live: boolean;
  joinNote?: string; // live feeds: drawn where the page connected
  stepMs: number;
  window: number; // rows per frame
  pxScale: number; // price units per dollar
  binSize: number; // dollars per row
  sizeUnit: string; // "shares", "BTC", ...
  clockBase: number; // wall-clock ms since midnight at t = 0
  frames: number; // frames filled so far
  // per frame
  bid: Num;
  ask: Num;
  lo: Int32Array; // lowest row in the frame
  bins: Uint8Array; // frames * window
  ladder: Num | null; // frames * 40: 10 bid (price, size) pairs then 10 ask pairs
  // prints, in time order
  nPrints: number;
  pt: Num;
  pPrice: Num;
  pQty: Num;
  pSide: Uint8Array;
  cumVol: Float64Array; // cumVol[i] = volume of the first i prints
}

/** price (in the replay's units) -> row */
export const binOf = (r: Replay, price: number) => price / r.pxScale / r.binSize;

export const sharesFromByte = (v: number) => (v ? (2 ** (v / 24) - 1) * 100 : 0);

/** Index of the first of the first n values that is >= v. */
export function lowerBound(a: Num, n: number, v: number): number {
  let lo = 0;
  let hi = n;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (a[mid] < v) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}

async function fetchBytes(url: string, onProgress?: (f: number) => void): Promise<Uint8Array> {
  const res = await fetch(url);
  if (!res.ok || !res.body) throw new Error(`could not load ${url} (${res.status})`);
  const total = Number(res.headers.get("content-length")) || 0;
  const reader = res.body.getReader();
  const chunks: Uint8Array[] = [];
  let got = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    chunks.push(value);
    got += value.byteLength;
    if (total) onProgress?.(Math.min(1, got / total));
  }
  let raw = new Uint8Array(got);
  let off = 0;
  for (const c of chunks) {
    raw.set(c, off);
    off += c.byteLength;
  }
  // inflate only if the server didn't already (gzip magic number)
  if (raw[0] === 0x1f && raw[1] === 0x8b) {
    const stream = new Blob([raw]).stream().pipeThrough(new DecompressionStream("gzip"));
    raw = new Uint8Array(await new Response(stream).arrayBuffer());
  }
  return raw;
}

export async function loadReplay(url: string, venue: string, onProgress?: (f: number) => void): Promise<Replay> {
  const b = await fetchBytes(url, onProgress);
  const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  if (b.byteLength < 40 || dv.getUint32(0, true) !== 0x31524654) throw new Error("not a tickforge replay file");
  const version = dv.getUint32(4, true);
  const window = dv.getUint32(8, true);
  const stepMs = dv.getUint32(12, true);
  const frames = dv.getUint32(16, true);
  const prints = dv.getUint32(20, true);
  // check the header against the file before sizing any array from it
  if (version < 1 || version > 2) throw new Error(`replay file version ${version} is not supported`);
  if (window < 1 || window > 4096 || stepMs < 1) throw new Error("replay file header is damaged");
  const frameBytes = 16 + window + (version >= 2 ? 160 : 0);
  if (40 + frames * frameBytes + prints * 13 !== b.byteLength) {
    throw new Error("replay file is truncated or damaged (its size doesn't match its header)");
  }
  const symbol = new TextDecoder().decode(b.subarray(24, 32)).replace(/\0+$/, "");
  const startNs = Number(dv.getBigUint64(32, true));

  const bid = new Uint32Array(frames);
  const ask = new Uint32Array(frames);
  const lo = new Int32Array(frames);
  const bins = new Uint8Array(frames * window);
  const ladderWords = version >= 2 ? 40 : 0;
  const ladder = ladderWords ? new Uint32Array(frames * ladderWords) : null;
  let off = 40;
  const fs = 16 + window + ladderWords * 4;
  for (let i = 0; i < frames; i++, off += fs) {
    bid[i] = dv.getUint32(off + 4, true);
    ask[i] = dv.getUint32(off + 8, true);
    lo[i] = dv.getInt32(off + 12, true);
    bins.set(b.subarray(off + 16, off + 16 + window), i * window);
    if (ladder) {
      for (let k = 0; k < ladderWords; k++) {
        ladder[i * ladderWords + k] = dv.getUint32(off + 16 + window + 4 * k, true);
      }
    }
  }
  const pt = new Uint32Array(prints);
  const pPrice = new Uint32Array(prints);
  const pQty = new Uint32Array(prints);
  const pSide = new Uint8Array(prints);
  const cumVol = new Float64Array(prints + 1);
  for (let i = 0; i < prints; i++, off += 13) {
    pt[i] = dv.getUint32(off, true);
    pPrice[i] = dv.getUint32(off + 4, true);
    pQty[i] = dv.getUint32(off + 8, true);
    pSide[i] = b[off + 12];
    cumVol[i + 1] = cumVol[i] + pQty[i];
  }
  return {
    symbol, venue, live: false, stepMs, window, pxScale: 10_000, binSize: 0.01, sizeUnit: "shares",
    clockBase: startNs / 1e6, frames, bid, ask, lo, bins, ladder,
    nPrints: prints, pt, pPrice, pQty, pSide, cumVol,
  };
}
