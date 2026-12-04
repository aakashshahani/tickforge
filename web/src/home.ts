import "./style.css";
import "./home.css";
import { Heatmap } from "./heatmap";
import { LiveFeed } from "./live";
import { lowerBound } from "./tfr";

// The overview's hero: the live bitcoin book behind the headline. Until it has data (or if
// the feed can't connect at all) the recorded clip underneath shows instead.
const canvas = document.querySelector<HTMLCanvasElement>("#heat")!;
const ticker = document.querySelector<HTMLElement>("#ticker")!;
const hero = document.querySelector<HTMLElement>(".hero")!;

async function main() {
  const feed = new LiveFeed("BTC-USD");
  const r = feed.r;
  r.joinNote = undefined; // the hero has no room for the explanation; the terminal has it
  const timeout = new Promise<"slow">((res) => setTimeout(() => res("slow"), 10_000));
  if ((await Promise.race([feed.start().then(() => "ok" as const), timeout])) !== "ok") {
    ticker.textContent = "Showing a recording: the live feed didn't connect";
    return;
  }

  const heat = new Heatmap(canvas);
  let range: [number, number] | null = null;
  let lastCal = 0;
  let lastText = 0;
  let shown = false;
  const fmt = new Intl.NumberFormat("en-US", { minimumFractionDigits: 2, maximumFractionDigits: 2 });

  const loop = (t: number) => {
    const now = Math.max(0, Date.now() - feed.epoch);
    // the window grows with the data, so the chart is full from the first seconds
    const span = Math.min(90_000, Math.max(12_000, now));
    if (t - lastCal > 4000) {
      heat.calibrate(r);
      lastCal = t;
    }
    heat.resize();
    const target = heat.fitRows(r, now, span);
    range = range ? [range[0] + (target[0] - range[0]) * 0.06, range[1] + (target[1] - range[1]) * 0.06] : target;
    heat.draw(r, { nowMs: now, spanMs: span, rLo: range[0], rHi: range[1] });
    if (!shown && now > 3000) {
      hero.classList.add("is-live");
      shown = true;
    }
    if (t - lastText > 250) {
      lastText = t;
      const end = lowerBound(r.pt, r.nPrints, now + 1);
      if (end > 0) {
        ticker.innerHTML = `<span class="dot"></span>Live: Coinbase BTC-USD <b>$${fmt.format(r.pPrice[end - 1])}</b>`;
      }
    }
    requestAnimationFrame(loop);
  };
  requestAnimationFrame(loop);
}

main();
