// Types for the Emscripten build of wasm/sim_wasm.cpp (scripts/build_wasm.sh).
export interface SimModule {
  HEAPF64: Float64Array;
  HEAPU8: Uint8Array;
  _tf_init(seed: number): void;
  _tf_advance(ms: number): void;
  _tf_now(): number;
  _tf_head(): number;
  _tf_rows(): number;
  _tf_ladder(): number;
  _tf_prints(): number;
  _tf_player(): number;
  _tf_orders(): number;
  _tf_board(): number;
  _tf_frame(): void;
  _tf_take_prints(): number;
  _tf_limit(side: number, price: number, qty: number): number;
  _tf_market(side: number, qty: number): number;
  _tf_cancel_all(): void;
  _tf_player_state(): number;
  _tf_scoreboard(): void;
  _tf_init_paired(seed: number, makers: number, makerHalf: number): void;
  _tf_step(ms: number): void;
  _tf_fair(): number;
  _tf_quote(): void;
  _tf_cancel(id: number): void;
}

declare const createModule: () => Promise<SimModule>;
export default createModule;
