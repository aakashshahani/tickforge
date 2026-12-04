import "./style.css";
import { clock, Heatmap, lowerBound } from "./heatmap";
import { loadReplay, sharesFromByte, type Replay } from "./tfr";

const $ = <T extends Element>(s: string) => document.querySelector(s) as T;

const fmtPx = (p: number) => (p / 10_000).toFixed(2);
const fmtQty = (q: number) =>
  q >= 1e6 ? `${(q / 1e6).toFixed(2)}M` : q >= 1e4 ? `${Math.round(q / 1e3)}k` : q.toLocaleString();

async function main() {
  const params = new URLSearchParams(location.search);
  const file = params.get("data") ?? "data/aapl.tfr.gz";
  const pct = $<HTMLElement>("#load-pct");
  let r: Replay;
  try {
    r = await loadReplay(file, (f) => (pct.textContent = ` ${Math.round(f * 100)}%`));
  } catch (e) {
    $<HTMLElement>("#loading").textContent = `Could not load the replay: ${(e as Error).message}`;
    return;
  }
  $<HTMLElement>("#loading").hidden = true;
  $<HTMLElement>("#sym").textContent = r.symbol;

  // running volume, so "volume so far" is a lookup instead of a sum every frame
  const cumVol = new Float64Array(r.pt.length + 1);
  for (let i = 0; i < r.pt.length; i++) cumVol[i + 1] = cumVol[i] + r.pQty[i];
  const endMs = r.frames * r.stepMs;
  const firstMid = (() => {
    for (let f = 0; f < r.frames; f++) if (r.bid[f] && r.ask[f]) return (r.bid[f] + r.ask[f]) / 2;
    return 0;
  })();

  const heat = new Heatmap($<HTMLCanvasElement>("#heat"));
  let now = Math.min(2 * 60_000, endMs); // start a couple of minutes in, so there is history
  let speed = 60;
  let span = 5 * 60_000;
  let playing = !matchMedia("(prefers-reduced-motion: reduce)").matches;
  let range: [number, number] | null = null;

  // ---- controls ----
  const playBtn = $<HTMLButtonElement>("#play");
  const setPlaying = (p: boolean) => {
    playing = p;
    playBtn.textContent = p ? "Pause" : "Play";
    playBtn.setAttribute("aria-label", p ? "Pause" : "Play");
  };
  setPlaying(playing);
  playBtn.addEventListener("click", () => setPlaying(!playing));
  window.addEventListener("keydown", (e) => {
    if (e.code === "Space") {
      e.preventDefault();
      setPlaying(!playing);
    }
  });
  const radios = (sel: string, attr: string, set: (v: number) => void) => {
    for (const b of document.querySelectorAll<HTMLButtonElement>(`${sel} button`)) {
      b.addEventListener("click", () => {
        set(Number(b.dataset[attr]));
        for (const o of document.querySelectorAll(`${sel} button`)) {
          o.setAttribute("aria-checked", String(o === b));
        }
      });
    }
  };
  radios(".speeds", "speed", (v) => (speed = v));
  radios(".zoom", "span", (v) => {
    span = v;
    range = null;
  });

  // ---- day scrubber: price path and volume per minute; click or drag to jump ----
  const scrub = $<HTMLCanvasElement>("#scrub");
  const sctx = scrub.getContext("2d")!;
  const perMin = new Float64Array(Math.ceil(endMs / 60_000));
  for (let i = 0; i < r.pt.length; i++) perMin[Math.min(perMin.length - 1, Math.floor(r.pt[i] / 60_000))] += r.pQty[i];
  const drawScrub = () => {
    const d = Math.min(window.devicePixelRatio || 1, 2);
    const W = (scrub.width = Math.round(scrub.clientWidth * d));
    const H = (scrub.height = Math.round(scrub.clientHeight * d));
    sctx.clearRect(0, 0, W, H);
    const maxV = Math.max(...perMin);
    sctx.fillStyle = "rgba(220,227,232,0.14)";
    perMin.forEach((v, i) => {
      const h = (v / maxV) * H * 0.55;
      sctx.fillRect((i / perMin.length) * W, H - h, Math.max(1, W / perMin.length - 1), h);
    });
    let lo = Infinity;
    let hi = -Infinity;
    for (let f = 0; f < r.frames; f += 20) if (r.bid[f]) { lo = Math.min(lo, r.bid[f]); hi = Math.max(hi, r.bid[f]); }
    sctx.beginPath();
    sctx.strokeStyle = "rgba(226,176,74,0.9)";
    sctx.lineWidth = 1.2 * d;
    for (let f = 0; f < r.frames; f += 20) {
      if (!r.bid[f]) continue;
      const x = (f / r.frames) * W;
      const y = H * 0.1 + (1 - (r.bid[f] - lo) / (hi - lo || 1)) * H * 0.8;
      if (f === 0) sctx.moveTo(x, y);
      else sctx.lineTo(x, y);
    }
    sctx.stroke();
    const px = (now / endMs) * W;
    sctx.fillStyle = "#dce3e8";
    sctx.fillRect(px - d, 0, 2 * d, H);
  };
  const seek = (e: PointerEvent) => {
    const rect = scrub.getBoundingClientRect();
    now = Math.max(0, Math.min(endMs - 1, ((e.clientX - rect.left) / rect.width) * endMs));
    range = null;
  };
  scrub.addEventListener("pointerdown", (e) => {
    scrub.setPointerCapture(e.pointerId);
    seek(e);
  });
  scrub.addEventListener("pointermove", (e) => e.buttons && seek(e));

  // ---- side panels ----
  const ladder = $<HTMLElement>("#ladder");
  const tape = $<HTMLOListElement>("#tape");
  const drawLadder = (f: number) => {
    const bins = r.bins.subarray(f * r.window, (f + 1) * r.window);
    const lo = r.lo[f];
    const bidC = Math.round(r.bid[f] / 100);
    const askC = Math.round(r.ask[f] / 100);
    const asks: [number, number][] = [];
    const bids: [number, number][] = [];
    if (r.ladder) {
      // exact levels straight from the rebuilt book
      const L = r.ladder.subarray(f * 40, f * 40 + 40);
      for (let k = 0; k < 9; k++) {
        if (L[2 * k]) bids.push([L[2 * k] / 100, L[2 * k + 1]]);
        if (L[20 + 2 * k]) asks.push([L[20 + 2 * k] / 100, L[21 + 2 * k]]);
      }
    } else {
      for (let c = askC; c < lo + r.window && asks.length < 9; c++) {
        const v = bins[c - lo];
        if (v) asks.push([c, sharesFromByte(v)]);
      }
      for (let c = bidC; c >= lo && bids.length < 9; c--) {
        const v = bins[c - lo];
        if (v) bids.push([c, sharesFromByte(v)]);
      }
    }
    const max = Math.max(1, ...asks.map((a) => a[1]), ...bids.map((b) => b[1]));
    const row = (cls: string, c: number, q: number) =>
      `<div class="lvl ${cls}"><span class="bar-fill" style="width:${(q / max) * 100}%"></span>` +
      `<span class="p">${(c / 100).toFixed(2)}</span><span class="s">${fmtQty(Math.round(q))}</span></div>`;
    ladder.innerHTML =
      asks.reverse().map(([c, q]) => row("ask", c, q)).join("") +
      `<div class="spread-row">spread ${((r.ask[f] - r.bid[f]) / 100).toFixed(0)}¢</div>` +
      bids.map(([c, q]) => row("bid", c, q)).join("");
  };
  let tapeFrom = -1;
  const drawTape = (end: number) => {
    const start = Math.max(0, end - 22);
    if (start === tapeFrom && tape.childElementCount) return;
    tapeFrom = start;
    let html = "";
    for (let i = end - 1; i >= start; i--) {
      const cls = r.pSide[i] === 2 ? "x" : r.pSide[i] === 0 ? "b" : "s";
      const big = r.pQty[i] >= 1000 ? " big" : "";
      html += `<li class="${cls}${big}"><span>${clock(r.pt[i], true)}</span>` +
        `<span>${fmtPx(r.pPrice[i])}</span><span>${fmtQty(r.pQty[i])}</span></li>`;
    }
    tape.innerHTML = html;
  };

  // ---- quote bar ----
  const qLast = $<HTMLElement>("#q-last");
  const qChg = $<HTMLElement>("#q-chg");
  const qSpread = $<HTMLElement>("#q-spread");
  const qVol = $<HTMLElement>("#q-vol");
  const qTime = $<HTMLElement>("#q-time");

  let last = performance.now();
  let lastUi = 0;
  const loop = (t: number) => {
    const dt = Math.min(0.1, (t - last) / 1000);
    last = t;
    if (playing) now = Math.min(endMs - 1, now + dt * speed * 1000);
    if (now >= endMs - 1) setPlaying(false);

    heat.resize();
    const target = heat.fitPrices(r, now, span);
    // ease the price window instead of snapping, so the chart doesn't jitter
    range = range
      ? [range[0] + (target[0] - range[0]) * 0.08, range[1] + (target[1] - range[1]) * 0.08]
      : target;
    heat.draw(r, { nowMs: now, spanMs: span, pLo: range[0], pHi: range[1] });

    // text panels at ~12 fps is plenty and keeps layout work off the hot path
    if (t - lastUi > 80) {
      lastUi = t;
      const f = Math.min(r.frames - 1, Math.floor(now / r.stepMs));
      const end = lowerBound(r.pt, now + 1);
      if (end > 0) {
        const p = r.pPrice[end - 1];
        qLast.textContent = fmtPx(p);
        const chg = (p - firstMid) / 10_000;
        qChg.textContent = `${chg >= 0 ? "+" : ""}${chg.toFixed(2)} (${((chg * 10_000 / firstMid) * 100).toFixed(2)}%)`;
        qChg.className = chg >= 0 ? "up" : "down";
      }
      if (r.bid[f] && r.ask[f]) qSpread.textContent = `${((r.ask[f] - r.bid[f]) / 100).toFixed(0)}¢`;
      qVol.textContent = fmtQty(cumVol[end]);
      qTime.textContent = clock(now, true);
      drawLadder(f);
      drawTape(end);
      drawScrub();
    }
    requestAnimationFrame(loop);
  };
  requestAnimationFrame(loop);
}

main();
