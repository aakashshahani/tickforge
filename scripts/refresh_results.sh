#!/usr/bin/env bash
# Reruns every study in the README on whatever the recorder has collected so far, and
# writes the output to data/results-<date>.txt (the README numbers come from there).
#
#   scripts/refresh_results.sh            # all recorded hours
#   scripts/refresh_results.sh 2026-12-05 # only hours from that UTC day
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
day=${1:-}
shopt -s nullglob
files=(data/coinbase/${day}*.jsonl.gz)
(( ${#files[@]} )) || { echo "no recordings for '${day}'"; exit 1; }
out=data/results-$(date -u +%Y-%m-%dT%H%M).txt

# The imbalance study runs on the Python module, which CMake builds next to the package and
# nothing else rebuilds: an old one silently gives old answers. Build it (and the tools) first.
cmake --build build
if [ ! -f build-py/build.ninja ] && [ ! -f build-py/Makefile ]; then
  cmake -S . -B build-py -G Ninja -DTICKFORGE_PYTHON=ON -DPython_EXECUTABLE=.venv/bin/python \
        -Dpybind11_DIR="$(.venv/bin/python -m pybind11 --cmakedir)"
fi
cmake --build build-py --target _tickforge

{
  echo "# ${#files[@]} hourly files: ${files[0]##*/} .. ${files[-1]##*/}"
  echo; echo "## replay check"
  # exit 3 means a file ended early: expected for the hour still being recorded (warned above)
  ./build/cb_replay "${files[@]}" || [ $? -eq 3 ]
  echo; echo "## backtest"
  ./build/backtest --product BTC-USD --qty 0.001 --max-inv 0.01 "${files[@]}"
  ./build/backtest --product ETH-USD --qty 0.03 --max-inv 0.3 "${files[@]}"
  ./build/backtest --product SOL-USD --qty 0.75 --max-inv 7.5 "${files[@]}"
  echo; echo "## how much speed is worth: the same market maker at four latencies"
  for ms in 1 10 50 200; do
    echo "### SOL-USD, ${ms} ms"
    ./build/backtest --product SOL-USD --qty 0.75 --max-inv 7.5 --latency-ms "$ms" "${files[@]}" | tail -4
    echo "### BTC-USD, ${ms} ms"
    ./build/backtest --product BTC-USD --qty 0.001 --max-inv 0.01 --latency-ms "$ms" "${files[@]}" | tail -4
  done
  echo; echo "## surveillance"
  ./build/surveil --product BTC-USD --min-notional 250000 "${files[@]}"
  ./build/surveil --product ETH-USD --min-notional 100000 "${files[@]}"
  ./build/surveil --product SOL-USD --min-notional 50000 "${files[@]}"
  echo; echo "## bot market vs real BTC"
  ./build/agent_sim --minutes 60 --seed 1 --real "${files[@]}"
  echo; echo "## order-book imbalance"
  IMBALANCE_PNG="${out%.txt}-imbalance.png" .venv/bin/python analysis/imbalance.py "${files[@]}"
} 2>&1 | tee "$out"
echo "wrote $out"
