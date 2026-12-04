#!/usr/bin/env bash
# Replays the whole ITCH file once and writes the web terminal's data:
#   web/public/data/<SYMBOL>.tfr.gz  one per stock
#   web/public/data/index.json       the list the stock picker reads
#
#   scripts/export_web.sh ~/data/itch/01302019.NASDAQ_ITCH50.gz AAPL,AMD,TSLA
set -euo pipefail

itch=${1:?usage: export_web.sh ITCH_FILE [SYMBOLS]}
symbols=${2:-AAPL,AMD,TSLA,NVDA,MSFT,AMZN,FB,NFLX}
root=$(cd "$(dirname "$0")/.." && pwd)
out=$root/web/public/data
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

mkdir -p "$out"
"$root/build/itch_replay" "$itch" --export "$symbols" --from 09:30:00 --to 16:00:00 \
  --step-ms 500 --out "$tmp" | grep '^exported'

shopt -s nullglob
entries=()
for f in "$tmp"/*.tfr; do
  sym=$(basename "$f" .tfr)
  gzip -9 -c "$f" > "$out/$sym.tfr.gz"
  entries+=("{\"symbol\":\"$sym\",\"file\":\"$sym.tfr.gz\",\"bytes\":$(stat -c %s "$out/$sym.tfr.gz")}")
done
(IFS=,; echo "[${entries[*]}]") > "$out/index.json"
du -ch "$out"/*.tfr.gz | tail -1
