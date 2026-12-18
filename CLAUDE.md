# tickforge: notes for AI coding agents

A C++20 exchange and matching engine (`include/`, `tools/`), its tests (`tests/`, doctest), fuzzers (`fuzz/`), benchmarks (`bench/`), Python bindings (`python/`), the WebAssembly bot market (`wasm/`) and the live site (`web/`). Read `README.md` before changing any number in it.

## Rules the code and tests enforce (do not weaken them)

- **Price-time priority.** Best price first; at one price, first in first out. The engine must stay identical to the brute-force reference matcher on random operations (`tests/`), and clean under AddressSanitizer and UndefinedBehaviorSanitizer (the `sanitizers` CI job).
- **Replay is lossless.** Replaying ITCH: no order referenced but never seen, no book crossed while trading. Replaying the Coinbase recordings must handle the A/B failover feeds and gaps (`python smoke_test.py` in CI).
- **Crash recovery is checked, not assumed.** The failover and replication drills in CI kill the primary and compare the backup's state; sync mode must never lose an accepted order.
- **Parsers survive hostile input.** `fuzz_itch`, `fuzz_coinbase` and `fuzz_engine` run for a minute each in CI; a crash found by a fuzzer becomes a regression test.
- **Benchmark numbers come from a run, with the machine and flags stated.** Never edit a latency or throughput figure in the README without re-running `bench_match` / `bench_compare` and saying where it ran. Compare against the reserved `std::map` baseline, not only the unreserved one.
- **No per-order heap allocation in matching.** Orders live in an index-linked pool (`order_book.hpp`) that doubles only when it runs out, and ids map through `id_map.hpp`, not `std::unordered_map`. Do not add node-based containers or I/O to the matching path; benchmarks size the pool up front.
- **Vendored code** (`third_party/`: doctest, simdjson) is not edited.

## Commands

```bash
cmake -S . -B build -G Ninja && cmake --build build
./build/tests
./build/bench_match
./build/failover --no-bench --orders 500000 --kill-ms 400
```

Fuzzing needs clang (`-DTICKFORGE_FUZZ=ON`); bindings need `-DTICKFORGE_PYTHON=ON` (see README "Building").
