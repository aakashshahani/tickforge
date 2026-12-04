// Records Coinbase's public level2 + trade feed to gzipped JSON lines, one file per hour:
//   data/coinbase/2026-12-04T09.jsonl.gz
// Each line is {"t": receive time in ms, "m": the message as sent}. A reconnect starts
// with a fresh book snapshot, so every file can be replayed from its first snapshot on.
//
//   node scripts/record_coinbase.mjs BTC-USD,ETH-USD,SOL-USD [out dir]
import { createWriteStream, mkdirSync } from "node:fs";
import { createGzip } from "node:zlib";
import { join } from "node:path";

const products = (process.argv[2] ?? "BTC-USD,ETH-USD,SOL-USD").split(",");
const dir = process.argv[3] ?? "data/coinbase";
mkdirSync(dir, { recursive: true });

let hour = "";
let gz = null;
let lines = 0;

function out() {
  const h = new Date().toISOString().slice(0, 13);
  if (h !== hour) {
    gz?.end();
    hour = h;
    gz = createGzip({ level: 6 });
    gz.pipe(createWriteStream(join(dir, `${h}.jsonl.gz`), { flags: "a" }));
    console.log(`${new Date().toISOString()} writing ${h}.jsonl.gz (${lines} lines so far)`);
  }
  return gz;
}

let delay = 1000;
function connect() {
  const ws = new WebSocket("wss://advanced-trade-ws.coinbase.com");
  ws.onopen = () => {
    delay = 1000;
    for (const channel of ["level2", "market_trades", "heartbeats"]) {
      ws.send(JSON.stringify({ type: "subscribe", product_ids: products, channel }));
    }
    console.log(`${new Date().toISOString()} connected: ${products.join(" ")}`);
  };
  ws.onmessage = (e) => {
    out().write(`{"t":${Date.now()},"m":${e.data}}\n`);
    lines++;
  };
  ws.onclose = () => {
    console.log(`${new Date().toISOString()} disconnected, retrying in ${delay} ms`);
    setTimeout(connect, delay);
    delay = Math.min(delay * 2, 60_000);
  };
  ws.onerror = () => {}; // onclose follows and handles the retry
}

// flush cleanly on Ctrl-C so the last file is a valid gzip
process.on("SIGINT", () => gz ? gz.end(() => process.exit(0)) : process.exit(0));
process.on("SIGTERM", () => gz ? gz.end(() => process.exit(0)) : process.exit(0));
connect();
