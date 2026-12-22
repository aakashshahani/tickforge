import "../style.css";
import "./lab.css";
import { TEMPLATES } from "./bots";
import { drawMarkets, drawTrace, money, type Row } from "./chart";
import { SETS, summarize, type MarketResult, type SetName, type Trace } from "./runner";
import { decode, encode, MAX_SOURCE } from "./share";
import type { Reply, Request } from "./worker";

const $ = <T extends Element>(s: string) => document.querySelector(s) as T;
const STUCK_MS = 6000; // no market finished for this long: the bot is in an endless loop

// ---- saved between visits; a browser that blocks storage just forgets ----
const store = {
  get: (k: string) => { try { return localStorage.getItem(`lab:${k}`); } catch { return null; } },
  set: (k: string, v: string) => { try { localStorage.setItem(`lab:${k}`, v); } catch { /* not saved */ } },
};

const code = $<HTMLTextAreaElement>("#code");
const gutter = $<HTMLElement>("#gutter");
const start = $<HTMLSelectElement>("#start-from");
const versus = $<HTMLSelectElement>("#versus");
const say = $<HTMLElement>("#say");
const report = $<HTMLElement>("#report");
const stop = $<HTMLButtonElement>("#stop");
const buttons: Record<SetName, HTMLButtonElement> = { practice: $("#run"), exam: $("#exam") };
code.maxLength = MAX_SOURCE;

for (const t of TEMPLATES) {
  start.add(new Option(t.name, t.id));
  versus.add(new Option(t.name, t.id));
}
versus.value = store.get("versus") ?? "nothing";
if (!versus.value) versus.value = "nothing";
versus.addEventListener("change", () => store.set("versus", versus.value));

// ---- editor ----
let errorLine = 0;
function drawGutter() {
  const n = code.value.split("\n").length;
  gutter.replaceChildren(...Array.from({ length: n }, (_, k) => {
    const s = document.createElement("span");
    s.textContent = String(k + 1);
    if (k + 1 === errorLine) s.className = "bad";
    return s;
  }));
  gutter.scrollTop = code.scrollTop;
}
function setCode(text: string) {
  code.value = text;
  errorLine = 0;
  drawGutter();
  code.scrollTop = 0;
}
const save = () => store.set("code", code.value);
code.addEventListener("input", () => {
  errorLine = 0;
  drawGutter();
  save();
});
code.addEventListener("scroll", () => (gutter.scrollTop = code.scrollTop));
let tabLeaves = false; // Esc then Tab leaves the editor, so the keyboard isn't trapped in it
code.addEventListener("keydown", (e) => {
  if ((e.ctrlKey || e.metaKey) && e.key === "Enter") {
    e.preventDefault();
    if (!buttons.practice.disabled) run("practice");
  } else if (e.key === "Escape") {
    tabLeaves = true;
  } else if (e.key === "Tab" && !e.shiftKey && !tabLeaves) {
    e.preventDefault();
    code.setRangeText("  ", code.selectionStart, code.selectionEnd, "end");
    code.dispatchEvent(new Event("input"));
  } else if (e.key !== "Tab" && e.key !== "Shift") {
    tabLeaves = false;
  }
});

start.addEventListener("change", () => {
  const t = TEMPLATES.find((x) => x.id === start.value);
  start.value = "";
  if (!t) return;
  const theirs = code.value.trim() && !TEMPLATES.some((x) => x.code === code.value);
  if (theirs && !confirm(`Replace your code with "${t.name}"? Your version will be lost.`)) return;
  setCode(t.code);
  save();
  tell(t.about);
});

function tell(text: string, bad = false) {
  say.textContent = text;
  say.classList.toggle("bad", bad);
}

// ---- running ----
let worker: Worker | null = null;
let watchdog = 0;
function busy(on: boolean) {
  for (const b of Object.values(buttons)) b.disabled = on;
  stop.hidden = !on;
}
function end() {
  clearTimeout(watchdog);
  worker?.terminate();
  worker = null;
  busy(false);
}
function ask(q: Request, onReply: (r: Reply) => void) {
  worker?.terminate();
  worker = new Worker(new URL("./worker.ts", import.meta.url), { type: "module", name: "bot" });
  const feed = () => {
    clearTimeout(watchdog);
    watchdog = window.setTimeout(() => {
      end();
      tell("Stopped: your bot took more than 6 seconds without finishing a market. Look for a loop that never ends.", true);
    }, STUCK_MS);
  };
  feed();
  worker.onmessage = (e: MessageEvent<Reply>) => {
    feed();
    onReply(e.data);
  };
  worker.onerror = (e) => {
    end();
    tell(`The lab could not start: ${e.message || "the worker failed to load"}.`, true);
  };
  worker.postMessage(q);
}
stop.addEventListener("click", () => {
  end();
  tell("Stopped.");
});
buttons.practice.addEventListener("click", () => run("practice"));
buttons.exam.addEventListener("click", () => run("exam"));

let last: { set: SetName; rows: Row[]; code: string } | null = null;
let picked: number | null = null;
let trace: Trace | null = null;

function run(set: SetName) {
  const source = code.value;
  const rival = TEMPLATES.find((t) => t.id === versus.value)!;
  const logs: string[] = [];
  errorLine = 0;
  drawGutter();
  busy(true);
  tell(`Running ${SETS[set].count} ${set} markets`);
  ask({ type: "run", set, bots: [source, rival.code] }, (r) => {
    if (r.type === "progress") tell(`Running ${set} market ${r.done} of ${r.total}`);
    else if (r.type === "log") logs.push(r.line);
    else if (r.type === "error") {
      end();
      errorLine = r.bot === 0 ? r.line ?? 0 : 0;
      drawGutter();
      tell(`${r.message}${r.line ? ` (line ${r.line})` : ""}`, true);
      showLogs(logs);
    } else if (r.type === "done") {
      end();
      const row = (name: string, results: MarketResult[]): Row => ({ name, results, ...summarize(results.map((x) => x.pnl)) });
      last = { set, rows: [row("Your bot", r.results[0]), row(rival.name, r.results[1])], code: source };
      if (set === "exam") store.set("exams", String(Number(store.get("exams") ?? 0) + 1));
      tell("");
      showLogs(logs);
      show();
      // open the market closest to the bot's average: neither its best day nor its worst
      const mine = last.rows[0];
      pick(mine.results.reduce((a, b) => (Math.abs(b.pnl - mine.mean) < Math.abs(a.pnl - mine.mean) ? b : a)).seed);
    }
  });
}

function showLogs(lines: string[]) {
  $<HTMLElement>("#log-box").hidden = lines.length === 0;
  $<HTMLElement>("#log").textContent = lines.join("\n");
}

// ---- results ----
const range = (low: number, high: number) => `${money(low)} to ${money(high)}`;
const mean = (xs: MarketResult[], k: keyof MarketResult) => xs.reduce((s, x) => s + x[k], 0) / xs.length;

function show() {
  if (!last) return;
  const { set, rows: [me, rival] } = last;
  report.hidden = false;
  $("#empty").toggleAttribute("hidden", true);
  const traded = me.results.some((r) => r.fills > 0);
  $("#headline").textContent = !traded ? "Your bot never traded."
    : me.low > 0 ? `Your bot makes ${money(me.mean)} a market.`
    : me.high < 0 ? `Your bot loses ${money(-me.mean)} a market.`
    : "Can't tell yet whether your bot makes money.";
  const diff = summarize(me.results.map((r, k) => r.pnl - rival.results[k].pnl));
  const against = diff.low > 0 ? `It beats "${rival.name}" by ${money(diff.mean)}` : diff.high < 0 ? `It does worse than "${rival.name}" by ${money(-diff.mean)}`
    : `It can't be told apart from "${rival.name}": the difference is ${money(diff.mean)}`;
  $("#detail").textContent = `${me.results.length} ${set} markets of five minutes. Average ${money(me.mean)}, and the true figure is probably between ${range(me.low, me.high)} (95% confidence). `
    + `${against} on the same markets (${range(diff.low, diff.high)}).`;
  const exams = Number(store.get("exams") ?? 0);
  $("#advice").textContent = set === "practice"
    ? "Practice markets are always the same 40, so changes that only suit them look good here. The exam uses 200 others."
    : exams > 1 ? `You have taken the exam ${exams} times on this device. The more often you change a bot because of its exam score, the less the score means.`
    : "These 200 markets are not used in practice, so this is the number to trust.";

  const cells: [string, (r: Row) => string][] = [
    ["Average profit", (r) => money(r.mean)],
    ["From the price of its trades", (r) => money(mean(r.results, "edge"))],
    ["From holding shares", (r) => money(mean(r.results, "holding"))],
    ["Markets with a profit", (r) => `${r.results.filter((x) => x.pnl > 0).length} of ${r.results.length}`],
    ["Worst market", (r) => money(Math.min(...r.results.map((x) => x.pnl)))],
    ["Largest fall within a market", (r) => money(Math.max(...r.results.map((x) => x.worstDip)))],
    ["Shares traded per market", (r) => Math.round(mean(r.results, "volume")).toLocaleString("en-US")],
    ["Orders refused per market", (r) => mean(r.results, "rejected").toLocaleString("en-US", { maximumFractionDigits: 1 })],
  ];
  $("#rival-name").textContent = rival.name;
  $("#numbers").replaceChildren(...cells.map(([label, f]) => {
    const tr = document.createElement("tr");
    for (const text of [label, f(me), f(rival)]) tr.append(Object.assign(document.createElement("td"), { textContent: text }));
    return tr;
  }));
  draw();
}

const tipBox = $<HTMLElement>("#tip");
function tip(e: Event | null, text = "") {
  tipBox.hidden = !e;
  if (!e) return;
  tipBox.textContent = text;
  const p = e as PointerEvent;
  tipBox.style.left = `${Math.max(8, Math.min(p.clientX + 12, innerWidth - tipBox.offsetWidth - 8))}px`;
  tipBox.style.top = `${p.clientY + 16 + tipBox.offsetHeight > innerHeight ? p.clientY - tipBox.offsetHeight - 10 : p.clientY + 16}px`;
}

const seedBox = $<HTMLSelectElement>("#seed");
seedBox.addEventListener("change", () => pick(Number(seedBox.value)));
function draw() {
  if (!last) return;
  drawMarkets($("#markets"), last.rows, picked, pick, tip);
  if (trace) drawTrace($("#trace"), trace, tip);
}

function pick(seed: number) {
  if (!last || stop.hidden === false) return;
  picked = seed;
  const mine = last.rows[0].results;
  seedBox.replaceChildren(...mine.map((r) => new Option(`Market ${r.seed}: ${money(r.pnl)}`, String(r.seed), false, r.seed === seed)));
  ask({ type: "trace", seed, bot: last.code }, (r) => {
    end();
    if (r.type === "trace") trace = r.trace;
    draw();
  });
}
new ResizeObserver(() => draw()).observe($("#markets"));

// ---- share ----
$("#share").addEventListener("click", async () => {
  const url = `${location.origin}${location.pathname}#bot=${await encode(code.value)}`;
  try {
    await navigator.clipboard.writeText(url);
    tell("Link copied. Anyone who opens it gets this code to read and run.");
  } catch {
    prompt("Copy this link:", url);
  }
});

async function open() {
  const shared = /^#bot=(.+)$/.exec(location.hash)?.[1];
  const saved = store.get("code");
  if (shared) {
    const source = await decode(shared);
    history.replaceState(null, "", location.pathname + location.search);
    if (source !== null && (!saved || saved === source || TEMPLATES.some((t) => t.code === saved)
      || confirm("Open the bot from this link? It will replace the code you have here."))) {
      setCode(source);
      save();
      tell("This bot came from a link. Read it, then run it when you like.");
      return;
    }
    if (source === null) tell("The bot in that link is damaged, so your own code is shown.", true);
  }
  setCode(saved ?? TEMPLATES[0].code);
}
window.addEventListener("hashchange", open);
open();
