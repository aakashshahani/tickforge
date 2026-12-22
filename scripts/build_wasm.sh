#!/usr/bin/env bash
# Compiles the agent market to WebAssembly for the web terminal's "play" page and bot lab.
# Needs Emscripten (https://emscripten.org): source emsdk_env.sh first, or use its image:
#   docker run --rm -v "$PWD:/src" emscripten/emsdk:4.0.10 scripts/build_wasm.sh
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
out=$root/web/src/wasm
mkdir -p "$out"

fns=_tf_init,_tf_advance,_tf_now,_tf_head,_tf_rows,_tf_ladder,_tf_prints,_tf_player,_tf_orders,_tf_board
fns=$fns,_tf_frame,_tf_take_prints,_tf_limit,_tf_market,_tf_cancel_all,_tf_player_state,_tf_scoreboard
fns=$fns,_tf_init_paired,_tf_step,_tf_fair,_tf_quote,_tf_cancel

# SINGLE_FILE embeds the .wasm in the .js, so the bundler has one file to deal with
em++ -std=c++20 -O3 -fno-exceptions -I"$root/include" "$root/wasm/sim_wasm.cpp" -o "$out/sim.js" \
  -sMODULARIZE=1 -sEXPORT_ES6=1 -sENVIRONMENT=web,worker -sSINGLE_FILE=1 -sFILESYSTEM=0 \
  -sALLOW_MEMORY_GROWTH=1 -sEXPORTED_FUNCTIONS="$fns" -sEXPORTED_RUNTIME_METHODS=HEAPF64,HEAPU8

ls -la "$out"
