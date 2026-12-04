"""Checks a recording against Coinbase's own one-minute candles.

Sums the recorded trade sizes per minute and compares them with the volume the exchange
reports for the same minutes. Only minutes the recording covers completely are compared.

    python3 scripts/check_volume.py data/coinbase/2026-12-04T08.jsonl.gz BTC-USD
"""
import gzip
import json
import sys
import urllib.request
import zlib
from collections import defaultdict
from datetime import datetime, timezone

path, product = sys.argv[1], sys.argv[2] if len(sys.argv) > 2 else "BTC-USD"

per_min = defaultdict(float)
first = last = None
try:
    with gzip.open(path, "rt") as f:
        for line in f:
            try:
                rec = json.loads(line)
            except json.JSONDecodeError:
                break  # the file is still being written
            m = rec["m"]
            if m.get("channel") != "market_trades":
                continue
            for ev in m["events"]:
                if ev["type"] != "update":
                    continue
                for t in ev["trades"]:
                    if t["product_id"] != product:
                        continue
                    # "2026-12-04T08:33:28.26735Z": the fraction has a varying number of digits
                    whole, _, frac = t["time"].rstrip("Z").partition(".")
                    ts = datetime.strptime(whole, "%Y-%m-%dT%H:%M:%S").replace(tzinfo=timezone.utc).timestamp()
                    ts += float("0." + (frac or "0"))
                    first = ts if first is None else min(first, ts)
                    last = ts if last is None else max(last, ts)
                    per_min[int(ts // 60) * 60] += float(t["size"])
except (EOFError, zlib.error):
    pass  # truncated tail of a file that is still open

url = f"https://api.exchange.coinbase.com/products/{product}/candles?granularity=60"
req = urllib.request.Request(url, headers={"User-Agent": "tickforge-check"})
candles = {int(c[0]): c[5] for c in json.load(urllib.request.urlopen(req, timeout=20))}

print(f"{'minute (UTC)':>12} {'recorded':>12} {'exchange':>12} {'diff':>9}")
for minute in sorted(per_min):
    if minute < first or minute + 60 > last:  # partially covered
        continue
    ours, theirs = per_min[minute], candles.get(minute)
    if theirs is None:
        continue
    when = datetime.fromtimestamp(minute, timezone.utc).strftime("%H:%M")
    print(f"{when:>12} {ours:12.6f} {theirs:12.6f} {ours - theirs:+9.6f}")
