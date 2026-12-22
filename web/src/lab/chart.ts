// The lab's two charts, drawn as SVG: how every market went, and one market up close.
import type { MarketResult, Trace } from "./runner";

const NS = "http://www.w3.org/2000/svg";
type Attrs = Record<string, string | number>;
function el(name: string, attrs: Attrs = {}, text?: string) {
  const e = document.createElementNS(NS, name);
  for (const [k, v] of Object.entries(attrs)) e.setAttribute(k, String(v));
  if (text !== undefined) e.textContent = text;
  return e;
}
export const money = (x: number, digits = 0) => {
  const s = Math.abs(x).toLocaleString("en-US", { minimumFractionDigits: digits, maximumFractionDigits: digits });
  return `${x < 0 && /[1-9]/.test(s) ? "−" : ""}$${s}`;
};

/** Round steps (1, 2 or 5 times a power of ten) covering lo..hi. */
export function ticks(lo: number, hi: number, about: number): number[] {
  const raw = (hi - lo) / about || 1;
  const p = 10 ** Math.floor(Math.log10(raw));
  const step = [1, 2, 5, 10].map((k) => k * p).find((s) => s >= raw)!;
  const out = [];
  for (let k = Math.ceil(lo / step - 1e-9); k * step <= hi + step * 1e-9; k++) out.push(k * step || 0); // || 0: never minus zero
  return out;
}

export interface Row { name: string; results: MarketResult[]; mean: number; low: number; high: number }

/** One dot per market, a row per bot, with the average and its range. */
export function drawMarkets(svg: SVGSVGElement, rows: Row[], selected: number | null, pick: (seed: number) => void, tip: (e: Event | null, text?: string) => void) {
  const W = svg.clientWidth || 600;
  const rowH = 74;
  const top = 6;
  const H = top + rows.length * rowH + 26;
  svg.setAttribute("viewBox", `0 0 ${W} ${H}`);
  svg.setAttribute("height", String(H));
  svg.replaceChildren();
  const all = rows.flatMap((r) => r.results.map((x) => x.pnl));
  let lo = Math.min(0, ...all);
  let hi = Math.max(0, ...all);
  const pad = (hi - lo) * 0.04 || 1;
  lo -= pad;
  hi += pad;
  const x = (v: number) => 8 + ((v - lo) / (hi - lo)) * (W - 16);

  for (const t of ticks(lo, hi, Math.max(2, W / 110))) {
    svg.append(el("line", { x1: x(t), x2: x(t), y1: top, y2: H - 22, class: t === 0 ? "zero" : "grid" }));
    const nearEdge = x(t) < 30 ? "start" : x(t) > W - 30 ? "end" : "middle";
    svg.append(el("text", { x: x(t), y: H - 6, "text-anchor": nearEdge, class: "tick" }, money(t)));
  }
  rows.forEach((r, i) => {
    const y0 = top + i * rowH;
    svg.append(el("text", { x: 8, y: y0 + 13, class: "name" }, r.name));
    const y = y0 + 40;
    // spread dots that would overlap up and down, so each market stays visible
    const lanes: number[] = [];
    for (const m of [...r.results].sort((a, b) => a.pnl - b.pnl)) {
      const px = x(m.pnl);
      let lane = lanes.findIndex((end) => px - end > 7);
      if (lane < 0) lane = lanes.length < 7 ? lanes.push(-1e9) - 1 : lanes.indexOf(Math.min(...lanes));
      lanes[lane] = px;
      const off = (lane % 2 ? 1 : -1) * Math.ceil(lane / 2) * 5;
      const label = `Market ${m.seed}: ${money(m.pnl)}`;
      const dot = el("circle", { cx: px, cy: y + off, r: 3.5, class: `dot ${m.pnl > 0 ? "won" : m.pnl < 0 ? "lost" : "even"}${i === 0 && m.seed === selected ? " picked" : ""}` });
      dot.addEventListener("pointerenter", (e) => tip(e, i === 0 ? `${label}. Click to see it.` : label));
      dot.addEventListener("pointerleave", () => tip(null));
      if (i === 0) dot.addEventListener("click", () => pick(m.seed));
      svg.append(dot);
    }
    const yb = y0 + 66;
    if (Number.isFinite(r.low) && r.high > r.low) svg.append(el("line", { x1: x(r.low), x2: x(r.high), y1: yb, y2: yb, class: "range" }));
    svg.append(el("path", { d: `M${x(r.mean)} ${yb - 5}l5 5-5 5-5-5z`, class: "mean" }));
  });
}

/** Price, hidden fair value and the bot's trades; below, its position and its profit. */
export function drawTrace(svg: SVGSVGElement, t: Trace, tip: (e: Event | null, text?: string) => void) {
  const W = svg.clientWidth || 600;
  const R = 54;
  const panels = [
    { key: "price", y: 18, h: 190, label: "Price" },
    { key: "position", y: 240, h: 60, label: "Position (shares)" },
    { key: "pnl", y: 332, h: 74, label: "Profit so far" },
  ] as const;
  const H = 430;
  svg.setAttribute("viewBox", `0 0 ${W} ${H}`);
  svg.setAttribute("height", String(H));
  svg.replaceChildren();
  const n = t.mid.length;
  const x = (s: number) => 4 + (s / n) * (W - R - 8);
  const line = (xs: number[], y: (v: number) => number) => xs.map((v, k) => `${k ? "L" : "M"}${x(k + 1).toFixed(1)} ${y(v).toFixed(1)}`).join("");

  const scales = panels.map((p) => {
    const vs = p.key === "price" ? [...t.mid, ...t.fair, ...t.fills.map((f) => f.price)] : [0, ...t[p.key]];
    let lo = Math.min(...vs);
    let hi = Math.max(...vs);
    if (hi - lo < 1e-9) (lo -= 1), (hi += 1);
    const pad = (hi - lo) * 0.05;
    lo -= pad;
    hi += pad;
    const y = (v: number) => p.y + p.h - ((v - lo) / (hi - lo)) * p.h;
    svg.append(el("text", { x: 4, y: p.y - 6, class: "name" }, p.label));
    for (const v of ticks(lo, hi, p.h / 20)) {
      svg.append(el("line", { x1: 4, x2: W - R, y1: y(v), y2: y(v), class: v === 0 && p.key !== "price" ? "zero" : "grid" }));
      const text = p.key === "price" ? `$${v.toFixed(2)}` : p.key === "pnl" ? money(v) : v.toLocaleString("en-US");
      svg.append(el("text", { x: W - R + 6, y: y(v) + 4, class: "tick" }, text));
    }
    return y;
  });
  for (let s = 0; s <= n; s += 60) svg.append(el("text", { x: x(s), y: H - 6, "text-anchor": s === 0 ? "start" : s === n ? "end" : "middle", class: "tick" }, `${s / 60}:00`));

  svg.append(el("path", { d: line(t.fair, scales[0]), class: "line fair" }));
  svg.append(el("path", { d: line(t.mid, scales[0]), class: "line price" }));
  // a busy bot trades hundreds of times: smaller marks then, so the price stays visible
  const small = t.fills.length > 150;
  for (const f of t.fills) {
    const px = x(f.t / 1000);
    const py = scales[0](f.price);
    if (small) {
      svg.append(el("circle", { cx: px, cy: py, r: 1.3, class: `fill ${f.side}` }));
      continue;
    }
    const d = f.side === "buy" ? `M${px} ${py + 1}l4 7h-8z` : `M${px} ${py - 1}l4 -7h-8z`;
    svg.append(el("path", { d, class: `fill ${f.side}` }));
  }
  svg.append(el("path", { d: line(t.position, scales[1]), class: "line plain" }));
  svg.append(el("path", { d: line(t.pnl, scales[2]), class: "line plain" }));

  const cross = el("line", { y1: panels[0].y, y2: H - 22, class: "cross", visibility: "hidden" });
  const hit = el("rect", { x: 0, y: 0, width: W - R, height: H - 20, fill: "transparent" });
  hit.addEventListener("pointermove", (e) => {
    const box = svg.getBoundingClientRect();
    const k = Math.min(n - 1, Math.max(0, Math.round((((e as PointerEvent).clientX - box.left - 4) / (W - R - 8)) * n) - 1));
    cross.setAttribute("x1", String(x(k + 1)));
    cross.setAttribute("x2", String(x(k + 1)));
    cross.setAttribute("visibility", "visible");
    const s = k + 1;
    tip(e, `${Math.floor(s / 60)}:${String(s % 60).padStart(2, "0")}  price $${t.mid[k].toFixed(2)}, worth $${t.fair[k].toFixed(2)}, position ${t.position[k].toLocaleString("en-US")}, profit ${money(t.pnl[k])}`);
  });
  hit.addEventListener("pointerleave", () => {
    cross.setAttribute("visibility", "hidden");
    tip(null);
  });
  svg.append(cross, hit);
}
