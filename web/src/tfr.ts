// Reads the replay files written by `itch_replay --export` (see tools/itch_replay.cpp).
//
//   header  u32 magic "TFR1", version, window (price bins), step_ms, frames, prints
//           char[8] symbol, u64 session start (ns since midnight)
//   frames  u32 t_ms, u32 best_bid, u32 best_ask, i32 lowest bin (cents), u8[window]
//   prints  u32 t_ms, u32 price, u32 qty, u8 side (0 buy aggressor, 1 sell, 2 auction)
//
// Prices are in 1/10,000 of a dollar, bins are whole cents, and each bin byte is
// resting size on a log scale: lots = 2^(v / 24) - 1, where a lot is 100 shares.

export interface Replay {
  symbol: string;
  startNs: number;
  stepMs: number;
  window: number;
  frames: number;
  // per frame
  t: Uint32Array;
  bid: Uint32Array;
  ask: Uint32Array;
  lo: Int32Array;
  bins: Uint8Array; // frames * window
  // prints, sorted by time
  pt: Uint32Array;
  pPrice: Uint32Array;
  pQty: Uint32Array;
  pSide: Uint8Array;
}

export const sharesFromByte = (v: number) => (v ? (2 ** (v / 24) - 1) * 100 : 0);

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

export async function loadReplay(url: string, onProgress?: (f: number) => void): Promise<Replay> {
  const b = await fetchBytes(url, onProgress);
  const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
  if (dv.getUint32(0, true) !== 0x31524654) throw new Error("not a tickforge replay file");
  const window = dv.getUint32(8, true);
  const stepMs = dv.getUint32(12, true);
  const frames = dv.getUint32(16, true);
  const prints = dv.getUint32(20, true);
  const symbol = new TextDecoder().decode(b.subarray(24, 32)).replace(/\0+$/, "");
  const startNs = Number(dv.getBigUint64(32, true));

  const t = new Uint32Array(frames);
  const bid = new Uint32Array(frames);
  const ask = new Uint32Array(frames);
  const lo = new Int32Array(frames);
  const bins = new Uint8Array(frames * window);
  let off = 40;
  const fs = 16 + window;
  for (let i = 0; i < frames; i++, off += fs) {
    t[i] = dv.getUint32(off, true);
    bid[i] = dv.getUint32(off + 4, true);
    ask[i] = dv.getUint32(off + 8, true);
    lo[i] = dv.getInt32(off + 12, true);
    bins.set(b.subarray(off + 16, off + fs), i * window);
  }
  const pt = new Uint32Array(prints);
  const pPrice = new Uint32Array(prints);
  const pQty = new Uint32Array(prints);
  const pSide = new Uint8Array(prints);
  for (let i = 0; i < prints; i++, off += 13) {
    pt[i] = dv.getUint32(off, true);
    pPrice[i] = dv.getUint32(off + 4, true);
    pQty[i] = dv.getUint32(off + 8, true);
    pSide[i] = b[off + 12];
  }
  return { symbol, startNs, stepMs, window, frames, t, bid, ask, lo, bins, pt, pPrice, pQty, pSide };
}

/** Index of the first print at or after `ms` (binary search). */
export function printIndexAt(r: Replay, ms: number): number {
  let lo = 0;
  let hi = r.pt.length;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (r.pt[mid] < ms) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}
