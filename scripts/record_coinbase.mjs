// Records Coinbase's public level2 + trade feed to gzipped JSON lines, one file per hour:
//   data/coinbase/2026-12-04T09.jsonl.gz
// Each line is {"t": receive time in ms, "c": connection, "m": the message as sent}.
//
// Two connections record the same feed side by side (an A and a B line, the way exchange
// feed handlers do it), started a moment apart and reconnecting independently. When one
// drops, the other is still there; the reader (include/tickforge/coinbase.hpp) follows one
// and switches to the other when it has to, and merges trades from both. A reconnect
// starts with a fresh book snapshot, so every file can be replayed from its first snapshot.
//
//   node scripts/record_coinbase.mjs BTC-USD,ETH-USD,SOL-USD [out dir] [connections]
import { createWriteStream, mkdirSync, readFileSync, unlinkSync, writeFileSync } from "node:fs";
import { createGzip } from "node:zlib";
import { join } from "node:path";

const products = (process.argv[2] ?? "BTC-USD,ETH-USD,SOL-USD").split(",");
const dir = process.argv[3] ?? "data/coinbase";
const connections = Number(process.argv[4] ?? 2);
mkdirSync(dir, { recursive: true });

// Only one recorder per directory: two would append two gzip streams to the same hourly
// file and interleave them, which ruins it. The lock holds our pid; a lock left behind by
// a recorder that died is noticed and taken over.
const lock = join(dir, "recorder.lock");
for (;;) {
  try {
    writeFileSync(lock, String(process.pid), { flag: "wx" });
    break;
  } catch {
    const pid = Number(readFileSync(lock, "utf8"));
    let alive = false;
    try {
      process.kill(pid, 0);
      alive = true;
    } catch {}
    if (alive) {
      console.error(`another recorder (pid ${pid}) is writing to ${dir}; not starting`);
      process.exit(1);
    }
    unlinkSync(lock);
  }
}
const unlock = () => {
  try {
    if (readFileSync(lock, "utf8") === String(process.pid)) unlinkSync(lock);
  } catch {}
};
process.on("exit", unlock);

let hour = "";
let gz = null;
let file = null; // the stream gz writes into
let lines = 0;

function out() {
  const h = new Date().toISOString().slice(0, 13);
  if (h !== hour) {
    gz?.end();
    hour = h;
    gz = createGzip({ level: 6 });
    // appending to an existing hour after a restart adds a second gzip member, which
    // gzip readers (zlib included) read straight through
    file = createWriteStream(join(dir, `${h}.jsonl.gz`), { flags: "a" });
    gz.pipe(file);
    console.log(`${new Date().toISOString()} writing ${h}.jsonl.gz (${lines} lines so far)`);
  }
  return gz;
}

function connect(c, delay = 1000) {
  const ws = new WebSocket("wss://advanced-trade-ws.coinbase.com");
  ws.onopen = () => {
    delay = 1000;
    for (const channel of ["level2", "market_trades", "heartbeats"]) {
      ws.send(JSON.stringify({ type: "subscribe", product_ids: products, channel }));
    }
    console.log(`${new Date().toISOString()} [${"AB"[c]}] connected: ${products.join(" ")}`);
  };
  ws.onmessage = (e) => {
    out().write(`{"t":${Date.now()},"c":${c},"m":${e.data}}\n`);
    lines++;
  };
  ws.onclose = () => {
    console.log(`${new Date().toISOString()} [${"AB"[c]}] disconnected, retrying in ${delay} ms`);
    setTimeout(() => connect(c, Math.min(delay * 2, 60_000)), delay);
  };
  ws.onerror = () => {}; // onclose follows and handles the retry
}

// Stopping: finish the gzip stream and wait until the file itself is closed. Exiting when
// gzip is done isn't enough, its last block may still be on its way to the file, and a
// cut-off gzip member hides everything appended after it from readers.
function shutdown() {
  if (!gz) process.exit(0);
  file.on("close", () => process.exit(0));
  gz.end();
}
process.on("SIGINT", shutdown);
process.on("SIGTERM", shutdown);
for (let c = 0; c < connections; c++) setTimeout(() => connect(c), c * 1500);
