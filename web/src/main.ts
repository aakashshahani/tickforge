import "./style.css";
import { clock, Heatmap } from "./heatmap";
import { LiveFeed, type Status } from "./live";
import { loadReplay, lowerBound, type Replay } from "./tfr";

const $ = <T extends Element>(s: string) => document.querySelector(s) as T;

const MARKETS = ["BTC-USD", "ETH-USD", "SOL-USD"];

async function main() {
  const params = new URLSearchParams(location.search);
  const file = params.get("data"); // a recorded session, e.g. ?data=data/AAPL.tfr.gz
  const want = (params.get("s") ?? MARKETS[0]).toUpperCase();
  const product = MARKETS.includes(want) ? want : MARKETS[0];

  const select = $<HTMLSelectElement>("#sym");
  select.innerHTML = MARKETS.map((m) => `<option${m === product ? " selected" : ""}>${m}</option>`).join("");
  select.addEventListener("change", () => {
    const next = new URLSearchParams();
    next.set("s", select.value);
    location.search = next.toString();
  });

  const statusEl = $<HTMLElement>("#status");
  const showStatus = (s: Status | "recorded") => {
    statusEl.dataset.state = s;
    statusEl.textContent = { connecting: "Connecting", live: "Live", reconnecting: "Reconnecting", recorded: "Recorded" }[s];
  };

  let r: Replay;
  let feed: LiveFeed | null = null;
  try {
    if (file) {
      const pct = $<HTMLElement>("#load-pct");
      r = await loadReplay(file, "Nasdaq, recorded session", (f) => (pct.textContent = ` ${Math.round(f * 100)}%`));
      select.replaceChildren(new Option(r.symbol)); // from the file: text, never markup
      showStatus("recorded");
    } else {
      showStatus("connecting");
      feed = new LiveFeed(product);
      feed.onStatus = showStatus;
      await feed.start();
      r = feed.r;
    }
  } catch (e) {
    $<HTMLElement>("#loading").textContent = `Could not load the data: ${(e as Error).message}`;
    return;
  }
  $<HTMLElement>("#loading").hidden = true;
  $<HTMLElement>("#venue").textContent = r.venue;
  document.body.classList.toggle("is-live", r.live);

  const fmtPx = (p: number) =>
    (p / r.pxScale).toLocaleString("en-US", { minimumFractionDigits: 2, maximumFractionDigits: 2 });
  const fmtSize = (q: number) => {
    if (r.sizeUnit === "shares") {
      return q >= 1e6 ? `${(q / 1e6).toFixed(2)}M` : q >= 1e4 ? `${Math.round(q / 1e3)}k` : Math.round(q).toLocaleString();
    }
    return q >= 1000 ? Math.round(q).toLocaleString() : q >= 10 ? q.toFixed(1) : q >= 1 ? q.toFixed(2) : q >= 0.0001 ? q.toFixed(4) : q.toFixed(8).replace(/0+$/, "");
  };
  const endMs = () => r.frames * r.stepMs;
  const firstMid = (r.bid[0] + r.ask[0]) / 2 || r.bid[0] || r.ask[0];
  $<HTMLElement>("#q-chg-label").textContent = `Since ${clock(r, 0)}`;

  const heat = new Heatmap($<HTMLCanvasElement>("#heat"));
  heat.calibrate(r);
  let now = r.live ? 0 : Math.min(2 * 60_000, endMs()); // a recording starts a couple of minutes in
  let speed = 60;
  let span = r.live ? 60_000 : 5 * 60_000;
  let zoomed = false; // once the viewer picks a window, it stays as they chose
  let playing = !r.live && !matchMedia("(prefers-reduced-motion: reduce)").matches;
  let following = r.live; // live: pinned to the newest data until the viewer looks back
  let range: [number, number] | null = null;
  if (feed) feed.onShift = (ms) => (now = Math.max(0, now - ms));

  // ---- controls ----
  const playBtn = $<HTMLButtonElement>("#play");
  const syncButton = () => {
    const label = r.live ? (following ? "Pause" : "Go live") : playing ? "Pause" : "Play";
    playBtn.textContent = label;
    playBtn.setAttribute("aria-label", label);
  };
  const toggle = () => {
    if (r.live) {
      following = !following;
      if (following) range = null;
    } else {
      playing = !playing;
    }
    syncButton();
  };
  syncButton();
  playBtn.addEventListener("click", toggle);
  window.addEventListener("keydown", (e) => {
    if (e.code === "Space" && !(e.target instanceof HTMLSelectElement)) {
      e.preventDefault();
      toggle();
    }
  });
  const radios = (sel: string, attr: string, set: (v: number) => void) => {
    const buttons = document.querySelectorAll<HTMLButtonElement>(`${sel} button`);
    for (const b of buttons) {
      b.addEventListener("click", () => {
        set(Number(b.dataset[attr]));
        for (const o of buttons) o.setAttribute("aria-checked", String(o === b));
      });
    }
  };
  radios(".speeds", "speed", (v) => (speed = v));
  radios(".zoom", "span", (v) => {
    span = v;
    zoomed = true;
    range = null;
  });
  for (const b of document.querySelectorAll<HTMLButtonElement>(".zoom button")) {
    b.setAttribute("aria-checked", String(Number(b.dataset.span) === span));
  }

  // ---- session scrubber: price path and volume; click or drag to look back ----
  const scrub = $<HTMLCanvasElement>("#scrub");
  const sctx = scrub.getContext("2d")!;
  const drawScrub = () => {
    const d = Math.min(window.devicePixelRatio || 1, 2);
    const W = (scrub.width = Math.round(scrub.clientWidth * d));
    const H = (scrub.height = Math.round(scrub.clientHeight * d));
    sctx.clearRect(0, 0, W, H);
    const total = endMs();
    if (!total) return;
    // a recording shows the whole session in minutes; live shows what it has seen so far
    const buckets = Math.min(240, Math.max(1, Math.ceil(total / (r.live ? 5_000 : 60_000))));
    const per = new Float64Array(buckets);
    for (let k = 0; k < buckets; k++) {
      const a = lowerBound(r.pt, r.nPrints, (k / buckets) * total);
      const b = lowerBound(r.pt, r.nPrints, ((k + 1) / buckets) * total);
      per[k] = r.cumVol[b] - r.cumVol[a];
    }
    const maxV = Math.max(1e-9, ...per);
    sctx.fillStyle = "rgba(220,227,232,0.14)";
    per.forEach((v, k) => {
      const h = (v / maxV) * H * 0.55;
      sctx.fillRect((k / buckets) * W, H - h, Math.max(1, W / buckets - 1), h);
    });
    const stride = Math.max(1, Math.floor(r.frames / 600));
    let lo = Infinity;
    let hi = -Infinity;
    for (let f = 0; f < r.frames; f += stride) {
      if (!r.bid[f]) continue;
      lo = Math.min(lo, r.bid[f]);
      hi = Math.max(hi, r.bid[f]);
    }
    sctx.beginPath();
    sctx.strokeStyle = "rgba(226,176,74,0.9)";
    sctx.lineWidth = 1.2 * d;
    let started = false;
    for (let f = 0; f < r.frames; f += stride) {
      if (!r.bid[f]) continue;
      const x = (f / r.frames) * W;
      const y = H * 0.1 + (1 - (r.bid[f] - lo) / (hi - lo || 1)) * H * 0.8;
      if (started) sctx.lineTo(x, y);
      else sctx.moveTo(x, y);
      started = true;
    }
    sctx.stroke();
    const px = (now / total) * W;
    sctx.fillStyle = "#dce3e8";
    sctx.fillRect(px - d, 0, 2 * d, H);
  };
  const seek = (e: PointerEvent) => {
    const rect = scrub.getBoundingClientRect();
    now = Math.max(0, Math.min(endMs() - 1, ((e.clientX - rect.left) / rect.width) * endMs()));
    range = null;
    if (r.live) {
      following = false;
      syncButton();
    }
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
    const asks: [number, number][] = [];
    const bids: [number, number][] = [];
    if (r.ladder) {
      const L = r.ladder.subarray(f * 40, f * 40 + 40);
      for (let k = 0; k < 9; k++) {
        if (L[2 * k]) bids.push([L[2 * k], L[2 * k + 1]]);
        if (L[20 + 2 * k]) asks.push([L[20 + 2 * k], L[21 + 2 * k]]);
      }
    }
    const max = Math.max(1e-9, ...asks.map((a) => a[1]), ...bids.map((b) => b[1]));
    const row = (cls: string, p: number, q: number) =>
      `<div class="lvl ${cls}"><span class="bar-fill" style="width:${(q / max) * 100}%"></span>` +
      `<span class="p">${fmtPx(p)}</span><span class="s">${fmtSize(q)}</span></div>`;
    ladder.innerHTML =
      `<div class="asks">${asks.reverse().map(([p, q]) => row("ask", p, q)).join("")}</div>` +
      `<div class="spread-row">spread ${fmtPx(r.ask[f] - r.bid[f])}</div>` +
      `<div class="bids">${bids.map(([p, q]) => row("bid", p, q)).join("")}</div>`;
  };
  let tapeKey = "";
  const drawTape = (end: number) => {
    const start = Math.max(0, end - 22);
    const key = `${start}:${end}`;
    if (key === tapeKey) return;
    tapeKey = key;
    let html = "";
    for (let i = end - 1; i >= start; i--) {
      const cls = r.pSide[i] === 2 ? "x" : r.pSide[i] === 0 ? "b" : "s";
      html += `<li class="${cls}"><span>${clock(r, r.pt[i], true)}</span>` +
        `<span>${fmtPx(r.pPrice[i])}</span><span>${fmtSize(r.pQty[i])}</span></li>`;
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
  let lastCalibrate = performance.now();
  const loop = (t: number) => {
    const dt = Math.min(0.1, (t - last) / 1000);
    last = t;
    if (feed) {
      if (following) now = Math.max(0, Math.min(Date.now() - feed.epoch, endMs()));
      // a live book's character settles over the first minutes, so keep re-fitting the colours
      if (t - lastCalibrate > 5000) {
        heat.calibrate(r);
        lastCalibrate = t;
      }
    } else if (playing) {
      now = Math.min(endMs() - 1, now + dt * speed * 1000);
      if (now >= endMs() - 1) {
        playing = false;
        syncButton();
      }
    }

    heat.resize();
    // live, just joined: show the data there is across the whole width instead of a sliver
    // at the right edge, widening to the chosen window as it fills
    const view = r.live && !zoomed ? Math.min(span, Math.max(6_000, now)) : span;
    const target = heat.fitRows(r, now, view);
    // ease the price window instead of snapping, so the chart doesn't jitter
    range = range
      ? [range[0] + (target[0] - range[0]) * 0.08, range[1] + (target[1] - range[1]) * 0.08]
      : target;
    heat.draw(r, { nowMs: now, spanMs: view, rLo: range[0], rHi: range[1] });

    // text panels at ~12 fps is plenty and keeps layout work off the hot path
    if (t - lastUi > 80) {
      lastUi = t;
      const f = Math.max(0, Math.min(r.frames - 1, Math.floor(now / r.stepMs)));
      const end = lowerBound(r.pt, r.nPrints, now + 1);
      if (end > 0) {
        const p = r.pPrice[end - 1];
        qLast.textContent = fmtPx(p);
        const chg = p - firstMid;
        qChg.textContent = `${chg >= 0 ? "+" : "−"}${fmtPx(Math.abs(chg))} (${((chg / firstMid) * 100).toFixed(2)}%)`;
        qChg.className = chg >= 0 ? "up" : "down";
      }
      if (r.bid[f] && r.ask[f]) qSpread.textContent = fmtPx(r.ask[f] - r.bid[f]);
      qVol.textContent = `${fmtSize(r.cumVol[end])}${r.sizeUnit === "shares" ? "" : ` ${r.sizeUnit}`}`;
      qTime.textContent = clock(r, now, true);
      drawLadder(f);
      drawTape(end);
      drawScrub();
    }
    requestAnimationFrame(loop);
  };
  requestAnimationFrame(loop);
}

main();
