import "./style.css";
import { clock, Heatmap } from "./heatmap";
import { Kind, KIND_NAMES, SimFeed } from "./sim";
import { lowerBound } from "./tfr";

const $ = <T extends Element>(s: string) => document.querySelector(s) as T;
// ?round=SECONDS shortens the round and ?demo=1 plays it by itself (for testing and recording)
const query = new URLSearchParams(location.search);
const ROUND_MS = (Number(query.get("round")) || 180) * 1000;
const DEMO = query.has("demo");

const money = (x: number) => `${x < 0 ? "−" : ""}$${Math.abs(x).toLocaleString("en-US", { minimumFractionDigits: 2, maximumFractionDigits: 2 })}`;
const shares = (q: number) => Math.round(q).toLocaleString("en-US");

async function main() {
  const params = new URLSearchParams(location.search);
  const seed = Number(params.get("seed")) || Math.floor(Math.random() * 1e9);
  const feed = new SimFeed();
  await feed.start(seed);
  const r = feed.r;

  const heat = new Heatmap($<HTMLCanvasElement>("#heat"));
  heat.calibrate(r);
  let lastCalibrate = 0;
  let span = 60_000;
  let range: [number, number] | null = null;
  let qty = 500;
  let roundStart = -1; // elapsed sim ms when the round began
  let over = false;

  // ---- controls ----
  const radios = (sel: string, attr: string, set: (v: number) => void) => {
    const buttons = document.querySelectorAll<HTMLButtonElement>(`${sel} button`);
    for (const b of buttons) {
      b.addEventListener("click", () => {
        set(Number(b.dataset[attr]));
        for (const o of buttons) o.setAttribute("aria-checked", String(o === b));
      });
    }
  };
  radios(".size", "qty", (v) => (qty = v));
  radios(".zoom", "span", (v) => {
    span = v;
    range = null;
  });

  const trading = () => roundStart >= 0 && !over;
  const lastFrame = () => Math.max(0, r.frames - 1);
  const act: Record<string, () => void> = {
    buy: () => feed.buyMarket(qty),
    sell: () => feed.sellMarket(qty),
    joinBid: () => r.bid[lastFrame()] && feed.limit(0, r.bid[lastFrame()], qty),
    joinAsk: () => r.ask[lastFrame()] && feed.limit(1, r.ask[lastFrame()], qty),
    cancel: () => feed.cancelAll(),
  };
  const guard = (f: () => void) => () => trading() && f();
  $("#buy-mkt").addEventListener("click", guard(act.buy));
  $("#sell-mkt").addEventListener("click", guard(act.sell));
  $("#join-bid").addEventListener("click", guard(act.joinBid));
  $("#join-ask").addEventListener("click", guard(act.joinAsk));
  $("#cancel").addEventListener("click", guard(act.cancel));
  window.addEventListener("keydown", (e) => {
    if (e.metaKey || e.ctrlKey || e.altKey || !trading()) return;
    const f = { b: act.buy, s: act.sell, j: act.joinBid, k: act.joinAsk, c: act.cancel }[e.key.toLowerCase()];
    if (f) {
      e.preventDefault();
      f();
    }
  });

  const intro = $<HTMLElement>("#intro");
  $("#start").addEventListener("click", () => {
    intro.hidden = true;
    roundStart = feed.elapsed;
  });
  if (DEMO) {
    intro.hidden = true;
    roundStart = feed.elapsed;
    const moves = [act.buy, act.joinBid, act.sell, act.joinAsk, act.cancel];
    const tick = () => {
      if (over) return;
      moves[Math.floor(Math.random() * moves.length)]();
      setTimeout(tick, 1500 + Math.random() * 2000);
    };
    setTimeout(tick, 1000);
  }
  $("#again").addEventListener("click", () => {
    const next = new URLSearchParams(location.search);
    next.delete("seed");
    location.search = next.toString();
  });

  // ---- side panels ----
  const ladder = $<HTMLElement>("#ladder");
  ladder.addEventListener("click", (e) => {
    // click a price in the book to rest an order there
    const row = (e.target as HTMLElement).closest<HTMLElement>(".lvl");
    if (!row || !trading()) return;
    feed.limit(row.classList.contains("bid") ? 0 : 1, Number(row.dataset.price), qty);
  });
  const drawLadder = (f: number, mine: Map<string, number>) => {
    const L = r.ladder!.subarray(f * 40, f * 40 + 40);
    const asks: [number, number][] = [];
    const bids: [number, number][] = [];
    for (let k = 0; k < 8; k++) {
      if (L[2 * k]) bids.push([L[2 * k], L[2 * k + 1]]);
      if (L[20 + 2 * k]) asks.push([L[20 + 2 * k], L[21 + 2 * k]]);
    }
    const max = Math.max(1, ...asks.map((a) => a[1]), ...bids.map((b) => b[1]));
    const row = (cls: string, p: number, q: number) => {
      const you = mine.get(`${cls}:${p.toFixed(2)}`);
      return `<div class="lvl ${cls}" data-price="${p.toFixed(2)}" title="Click to ${cls === "bid" ? "buy" : "sell"} ${qty} here">` +
        `<span class="bar-fill" style="width:${(q / max) * 100}%"></span>` +
        `<span class="p">${p.toFixed(2)}</span><span class="s">${you ? `<b>you ${shares(you)}</b> ` : ""}${shares(q)}</span></div>`;
    };
    ladder.innerHTML =
      `<div class="asks">${asks.reverse().map(([p, q]) => row("ask", p, q)).join("")}</div>` +
      `<div class="spread-row">spread ${(r.ask[f] - r.bid[f]).toFixed(2)}</div>` +
      `<div class="bids">${bids.map(([p, q]) => row("bid", p, q)).join("")}</div>`;
  };
  const tape = $<HTMLOListElement>("#tape");
  const drawTape = () => {
    let html = "";
    for (let i = r.nPrints - 1; i >= Math.max(0, r.nPrints - 10); i--) {
      const you = r.pMaker[i] === Kind.Player || r.pTaker[i] === Kind.Player;
      html += `<li class="${r.pSide[i] === 0 ? "b" : "s"}${you ? " you" : ""}">${r.pPrice[i].toFixed(2)} <span>${shares(r.pQty[i])}</span></li>`;
    }
    tape.innerHTML = html;
  };

  const status = $<HTMLElement>("#status");
  const clockEl = $<HTMLElement>("#clock");
  const pPos = $<HTMLElement>("#p-pos");
  const pPnl = $<HTMLElement>("#p-pnl");
  const pVol = $<HTMLElement>("#p-vol");

  const finish = () => {
    over = true;
    feed.cancelAll();
    status.textContent = "Round over";
    status.dataset.state = "reconnecting";
    reveal();
  };

  // What the round looked like from the other side of the player's trades.
  const reveal = () => {
    const by = new Map<Kind, { vol: number; edge: number }>();
    for (let i = 0; i < r.nPrints; i++) {
      const youMaker = r.pMaker[i] === Kind.Player;
      const youTaker = r.pTaker[i] === Kind.Player;
      if (!youMaker && !youTaker) continue;
      const other = (youMaker ? r.pTaker[i] : r.pMaker[i]) as Kind;
      // pSide is the aggressor; were we the buyer?
      const youBought = youTaker ? r.pSide[i] === 0 : r.pSide[i] === 1;
      const fair = r.fair[Math.min(r.frames - 1, Math.floor(r.pt[i] / r.stepMs))];
      const edge = (youBought ? fair - r.pPrice[i] : r.pPrice[i] - fair) * r.pQty[i];
      const e = by.get(other) ?? { vol: 0, edge: 0 };
      e.vol += r.pQty[i];
      e.edge += edge;
      by.set(other, e);
    }
    const board = feed.scoreboard();
    const you = board[Kind.Player];
    $("#verdict").textContent =
      you.volume === 0 ? "You sat this one out" : you.pnl >= 0 ? `You made ${money(you.pnl)}` : `You lost ${money(-you.pnl)}`;

    // Split the result in two: what each trade was worth the moment it happened (edge),
    // and what happened to the shares held afterwards (inventory).
    const total = [...by.values()].reduce((a, b) => a + b.vol, 0);
    const edge = [...by.values()].reduce((a, b) => a + b.edge, 0);
    const inventory = you.pnl - edge;
    const informed = by.get(Kind.Informed);
    const parts: string[] = [];
    if (!total) {
      parts.push("No trades, no risk, and no money. The informed trader made its money from everybody else instead.");
    } else {
      parts.push(
        `Measured against the fair value at the moment you traded, your trades ${edge >= 0 ? "made" : "lost"} ${money(Math.abs(edge))}; ` +
          `holding the shares afterwards ${inventory >= 0 ? "made" : "cost"} ${money(Math.abs(inventory))}.`,
      );
      if (Math.abs(inventory) > Math.abs(edge)) {
        parts.push(
          inventory < 0
            ? "Most of the result was the position, not the trades: the price moved while you held it. That's inventory risk, and it's why market makers try to stay close to flat."
            : "Most of the result came from holding a position while the price moved your way. Good call, or good luck: one round can't tell the two apart.",
        );
      } else if (informed && informed.edge < 0 && informed.vol / total > 0.15) {
        parts.push(
          `${Math.round((informed.vol / total) * 100)}% of your shares traded with the informed trader, which cost ${money(-informed.edge)} on the spot. When the one trader who knows the value is happy to take the other side, that's bad news. It's called adverse selection, and it's why spreads exist.`,
        );
      } else {
        const worst = [...by.entries()].sort((a, b) => a[1].edge - b[1].edge)[0];
        parts.push(
          worst[1].edge < 0
            ? `Your costliest counterparties were the ${KIND_NAMES[worst[0]].toLowerCase()} (${money(-worst[1].edge)}).${worst[0] === Kind.MarketMaker ? " That's the spread: crossing it every time is a steady cost." : ""}`
            : "You got the better side of every kind of trader you met.",
        );
      }
    }
    $("#lesson").textContent = parts.join(" ");

    $("#board").innerHTML = board
      .filter((b) => b.count > 0)
      .sort((a, b) => b.pnl - a.pnl)
      .map((b) => `<tr class="${b.kind === Kind.Player ? "me" : ""}"><td>${b.name}${b.count > 1 ? ` (${b.count})` : ""}</td><td>${shares(b.volume)}</td><td class="${b.pnl >= 0 ? "up" : "down"}">${money(b.pnl)}</td></tr>`)
      .join("");
    $<HTMLElement>("#reveal").hidden = false;
  };

  let last = performance.now();
  let lastUi = 0;
  const loop = (t: number) => {
    const dt = Math.min(100, t - last);
    last = t;
    if (!over) feed.advance(dt);
    const now = feed.elapsed;
    if (trading() && now - roundStart >= ROUND_MS) finish();
    if (t - lastCalibrate > 5000) {
      heat.calibrate(r);
      lastCalibrate = t;
    }

    heat.resize();
    const target = heat.fitRows(r, now, span);
    range = range ? [range[0] + (target[0] - range[0]) * 0.08, range[1] + (target[1] - range[1]) * 0.08] : target;
    const player = feed.player();
    const startPrint = roundStart >= 0 ? lowerBound(r.pt, r.nPrints, roundStart) : r.nPrints;
    heat.draw(r, {
      nowMs: now,
      spanMs: span,
      rLo: range[0],
      rHi: range[1],
      fair: over ? r.fair : undefined,
      orders: player.orders,
      mine: (i) => i >= startPrint && (r.pMaker[i] === Kind.Player || r.pTaker[i] === Kind.Player),
    });

    if (t - lastUi > 80) {
      lastUi = t;
      const f = lastFrame();
      const end = r.nPrints;
      if (end) $("#q-last").textContent = r.pPrice[end - 1].toFixed(2);
      $("#q-spread").textContent = (r.ask[f] - r.bid[f]).toFixed(2);
      $("#q-vol").textContent = shares(r.cumVol[end] - r.cumVol[Math.min(end, startPrint)]);
      const left = roundStart < 0 ? ROUND_MS : Math.max(0, ROUND_MS - (now - roundStart));
      const mmss = `${Math.floor(left / 60000)}:${String(Math.floor((left / 1000) % 60)).padStart(2, "0")}`;
      clockEl.textContent = over ? `Round over at ${clock(r, now, true)}` : `${mmss} left`;
      if (!over) status.textContent = roundStart < 0 ? "Bots warming up" : `Round ${mmss}`;
      pPos.textContent = shares(player.position);
      pPnl.textContent = money(player.pnl);
      pPnl.className = player.pnl >= 0 ? "up" : "down";
      pVol.textContent = shares(player.volume);
      const mine = new Map<string, number>();
      for (const o of player.orders) {
        const k = `${o.side === 0 ? "bid" : "ask"}:${o.price.toFixed(2)}`;
        mine.set(k, (mine.get(k) ?? 0) + o.qty);
      }
      drawLadder(f, mine);
      drawTape();
    }
    requestAnimationFrame(loop);
  };
  requestAnimationFrame(loop);
}

main();
