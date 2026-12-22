// The user's code runs here, never on the page. In production this file is served with its own
// Content-Security-Policy (public/vercel.json): it may run code from text, which the page may
// not, and it may not open any connection, so a bot from someone else's link can't send
// anything anywhere. Stopping a bot that never returns is the page's job: it ends the worker.
import createModule, { type SimModule } from "../wasm/sim.js";
import { BotError, runMarket, SETS, type MarketResult, type SetName, type Trace } from "./runner";

export type Request =
  | { type: "run"; set: SetName; bots: string[] }
  | { type: "trace"; seed: number; bot: string };
export type Reply =
  | { type: "progress"; done: number; total: number }
  | { type: "log"; line: string }
  | { type: "done"; results: MarketResult[][] }
  | { type: "trace"; trace: Trace; result: MarketResult }
  | { type: "error"; bot: number; message: string; line?: number; seed?: number };

const send = (r: Reply) => postMessage(r);
let module: Promise<SimModule> | undefined;

onmessage = async (e: MessageEvent<Request>) => {
  const q = e.data;
  let at = { bot: 0, seed: 0 };
  try {
    const m = await (module ??= createModule());
    if (q.type === "trace") {
      const { result, trace } = runMarket(m, q.bot, q.seed, { trace: true });
      return send({ type: "trace", trace: trace!, result });
    }
    const { first, count } = SETS[q.set];
    const results: MarketResult[][] = q.bots.map(() => []);
    for (let k = 0; k < count; k++) {
      for (let b = 0; b < q.bots.length; b++) {
        at = { bot: b, seed: first + k };
        // only the user's own bot prints, and only on the first market
        const log = b === 0 && k === 0 ? (line: string) => send({ type: "log", line }) : undefined;
        results[b].push(runMarket(m, q.bots[b], first + k, { log }).result);
      }
      send({ type: "progress", done: k + 1, total: count });
    }
    send({ type: "done", results });
  } catch (err) {
    const known = err instanceof BotError;
    send({ type: "error", ...at, message: known ? err.message : `The lab itself failed: ${String(err)}`, line: known ? err.line : undefined });
  }
};
