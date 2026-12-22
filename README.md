# tickforge

An exchange and matching engine in C++20, tested on real market data.

**Live site: [tickforge-exchange.vercel.app](https://tickforge-exchange.vercel.app)**: today's bitcoin, ether and solana order books as they change, [a bot lab](https://tickforge-exchange.vercel.app/lab) for writing your own trading bot, and [a market of bots you can trade against](https://tickforge-exchange.vercel.app/play).

![The live terminal: Coinbase's bitcoin order book as a heatmap, December 2026](assets/live.webp)

*Bitcoin on Coinbase, live. Brighter means more size resting at that price; dots are trades, green when a buyer crossed the spread and red when a seller did.*

## At a glance

| part | headline | how I know it's right |
|---|---|---|
| **Matching engine** (C++20) | ~110 ns median per order, 12 to 14 M orders/s on one core, 1.3 to 1.4x the throughput of a textbook std::map book | identical to a brute-force reference on 100,000 random operations (orders and cancels); clean under AddressSanitizer and UBSan |
| **A full Nasdaq day** (ITCH 5.0) | 368 M messages replayed in 132 s | not one order goes missing, no book crosses while trading |
| **Live 2026 order books** | BTC, ETH and SOL drawn in the browser as they change | [see it](https://tickforge-exchange.vercel.app/live) |
| **Recording the market** | two connections side by side, with failover | recorded volume matched Coinbase's own one-minute candles to the sixth decimal shown, in the two minutes checked so far |
| **Queue-aware backtests** | a price-only backtest credits a market maker with up to 2× the fills it would get | three fill models on the same data; the difference is the queue |
| **Spoofing surveillance** | 393 of 417 planted spoofs caught over 16 hours, no decoy flagged (plants drawn inside the detector's own limits) | 23 of the 24 misses traced to the same cause |
| **Crash recovery** | a backup on its own journal, fed over TCP, takes over in ~10 ms | 64 crash tests: identical state every time, and sync mode never lost an accepted order; the drills run in CI |
| **A market of bots** | 14 bots on the real engine, in WebAssembly | calibrated until its prices show fat tails and volatility clustering like real bitcoin's (checked on the same statistics it was tuned on); [play it](https://tickforge-exchange.vercel.app/play) |
| **Reading the book** (Python) | 55 to 57% of next-second BTC and SOL moves called right, against 50 to 52.5% for the simple rules | 16 hours, out of sample, trained and tested in time order |

Everything below explains each row: what it does, how it was measured, and what went wrong on the way.

## What this is, in plain English

When you buy a share or a bitcoin, your order goes to an exchange. The exchange keeps a list of everyone who wants to buy (bids) and everyone who wants to sell (asks), each at their own price. That list is the **order book**. When a buyer and a seller agree on a price, the exchange matches them and a trade happens. The program that does the matching is the **matching engine**, and it is the heart of every stock and crypto exchange.

tickforge is my own version of that machinery, plus the tools a trading firm builds around it:

1. **The engine.** It takes orders, keeps the book, and matches them under the same rules real exchanges use: the best price goes first, and at the same price, whoever arrived first goes first.
2. **A real day of the US stock market.** Nasdaq publishes a sample of its raw data feed: every order placed, changed, cancelled and traded on a trading day. tickforge reads all 368 million messages and rebuilds every stock's order book exactly as it stood at every moment. If my code were wrong anywhere, the books would end up in impossible states, like a buyer offering more than a seller asks without a trade happening. That never occurs.
3. **Today's market, live.** The terminal shows the order book as a heatmap: brighter means more shares or coins waiting at that price, the lines are the best bid and ask, and the dots are trades. Big walls of orders, prices running into them and eating through them: you can watch it happen.
4. **Backtesting with queue position.** A market maker earns money by always offering to buy a little below the price and sell a little above it. The trap is that your order waits in a queue behind everyone who got there first. A simple backtest ignores the queue and assumes you get filled whenever the price touches yours. tickforge tracks your place in the queue from the real data, and the difference is the most interesting result in this repo (below).

## Results

### The engine

| | |
|---|---|
| throughput | 12.3 to 14.2 million orders/s, one core |
| latency per order | p50 100 to 120 ns, p99 about 0.5 µs, p99.9 about 1 µs; the single worst of 5 million was 55 to 210 µs over eight runs (one sample, so it moves with whatever else the OS is doing) |
| self-trade prevention | an order can name its owner; it then never trades with that owner's other orders, and cancels either itself or the resting order ([why it works this way](docs/adr/0002-self-trade-prevention.md)) |
| correctness | identical to a brute-force reference matcher on 100,000 random operations, orders and cancels (20 seeds of 5,000, half of them with owners), clean under AddressSanitizer and UndefinedBehaviorSanitizer |

Measured with `bench_match` on an AMD Ryzen 7 5800HS laptop under WSL2, GCC 11, `-O3 -march=native`: 5 million operations around a moving price, three seeds: limit orders, 1 in 10 of them priced at or through the touch so it trades, and cancels (about a third of all operations). No market or IOC orders; the flow is in `bench/flow.hpp`, shared with `bench_compare`.

**Against the book most people would write first.** `bench_compare` runs the same 5 million operations through this engine and through a textbook one: a `std::map` of price levels, each a `std::list` of orders, with a `std::unordered_map` from order id to its place in a list. All of them produce exactly the same events (checked with the running hash the crash drills use). The tickforge engine is sized up front for 4 million orders, so the fair comparison gives the textbook book's hash map the same head start (`reserve`); the unreserved row is the same book left to grow on its own. Three seeds, one session:

| | throughput | median | p99 | p99.9 | worst |
|---|---:|---:|---:|---:|---:|
| tickforge | 14.0 to 16.3 M ops/s | 80 to 90 ns | 0.44 µs | 0.77 to 0.80 µs | 63 to 250 µs |
| `std::map` + `std::list`, reserved | 10.9 to 12.0 M ops/s | 80 ns | 0.61 to 0.70 µs | 1.15 to 1.29 µs | 71 to 569 µs |
| `std::map` + `std::list`, unreserved | 7.8 to 8.7 M ops/s | 90 to 100 ns | 0.67 to 0.83 µs | 1.21 to 1.45 µs | 10 to 17 ms |

Against the fair baseline that's 1.3 to 1.4 times the throughput and a p99 1.4 to 1.6 times lower. It's not a landslide in the middle: the typical order costs about the same either way, and the textbook book even rests a new order about 10 ns faster, because a tree with a few hundred levels is small enough to stay in cache. Trades and cancels are where the flat arrays and the index-linked queues pay off: 110 to 120 ns against 120 to 140 ns for a trade, 60 to 70 ns against 110 to 120 ns for a cancel. The single worst operation swings from run to run on both (it's one sample out of 5 million, and mostly a matter of what else the OS was doing). The 10 to 17 ms worst cases of the unreserved book are its hash map rehashing everything it holds in the middle of an order; reserving the map up front removes them, which is why that row isn't the comparison.

### A full Nasdaq day (January 30, 2019)

| | |
|---|---|
| messages | 368,366,634 (11.25 GB uncompressed) |
| replay time | 132 s, 2.8 million messages/s, straight from the gzip file |
| order books rebuilt | every listed stock, 1.74 million resting orders at the peak |
| orders referenced but never seen | 0 |
| books crossed during trading | 0 |
| memory | 322 MB |

The free sample Nasdaq publishes is from 2019; recent ITCH data costs money. That's fine for this part, because here the data is the test: a parser and book that survive 368 million real messages without a single inconsistency are right.

Busiest names that day: AMD (36.9M shares), HMNY, SPY, VALE, EEM, AAPL (11.4M) and FB.

### 2026 crypto data

`scripts/record_coinbase.mjs` records Coinbase's public order book and trade feeds for BTC, ETH and SOL around the clock, one gzipped file per hour. `cb_replay` rebuilds the books from those files at 1.6 million book updates a second on the 16-hour run below (up to 2.6 million on short ones) and checks them: sequence gaps, missed trade IDs, crossed books.

Coinbase drops connections now and then, and a dropped connection means missed trades: the first time it happened, 1.2 seconds cost 51 of them. So the recorder holds two connections side by side, the way exchange feed handlers subscribe to an A and a B line, and the reader follows one and switches to the other's book the moment the first drops or skips a message, merging trades from both by trade id. The merge remembers the last 65,536 ids of each market rather than only the newest, so a trade that only the slower line has is kept even when it arrives late (three hours of recordings replayed identically with the older newest-id rule, so it has not mattered in practice yet). It earned its keep the same afternoon: line A dropped twice within two minutes, line B carried on, and the replay of that hour has not one missing trade id in any of the three markets. Over four hours of A/B recording the reader switched books five times without a sequence gap, and 662,216 trades that both lines delivered were each kept once. The longest clean run so far, 16 hours on December 5 (7.9 million messages, 27 GB of JSON, replayed in 72 s), has no sequence gaps and no missing trade ids in any market; the reader switched lines twice, and 4,983,200 trades were delivered twice and kept once.

To check the recording against something independent, `scripts/check_volume.py` adds up the recorded trades per minute and compares them with the volume Coinbase reports in its own one-minute candles. So far that check covers the two minutes below; the script asks for the most recent candles only, so it can't yet re-check older recordings:

```
minute (UTC)     recorded     exchange      diff
       08:34   728.819512   728.819512 +0.000000
       08:35   230.861234   230.861234 +0.000000
```

(BTC on December 4, 2026, during a run from $50,150 to $51,130 in two minutes.)

### The backtest that lies, and the one that doesn't

The strategy is a plain market maker: one order on each side at the best price, leaning its quotes against its inventory, re-quoting at most every 200 ms, with 50 ms between deciding and the order arriving. Plain on purpose: the subject is how fills are simulated, not finding an edge.

It runs three times in one pass over the same data, with three ideas of when you get filled:

- **naive**: any trade at your price fills you. This is what a backtest built from prices and trades gives you.
- **risk-averse**: you join the back of the queue. Trades eat the queue in front of you first; cancellations are assumed to come from behind you.
- **pro-rata**: like risk-averse, but cancellations are spread evenly through the queue, so some come from in front of you.

SOL-USD, 16 hours on December 5, 2026 (00:00 to 16:06 UTC):

| fill model | SOL traded | P&L (bp of volume) | filled by sweeps | value 1 s after the fill |
|---|---:|---:|---:|---:|
| naive | 44,425 | −0.56 | 19% | −0.56 bp |
| risk-averse | 24,865 | −1.37 | 51% | −1.38 bp |
| pro-rata | 26,115 | −1.31 | 48% | −1.35 bp |

The naive backtest credits you with 1.8 times the volume, and the extra fills are the good ones: the price touches your order and turns around. In reality those went to whoever was ahead of you. The fills you really get are mostly the ones where somebody sweeps through your price on the way somewhere else, so a second later the market has moved against you. That's adverse selection, and a price-only backtest hides it: it more than halves the loss.

On BTC the gap is smaller (1.3 times the volume), because Coinbase's best levels in BTC are tiny (often 0.0002 BTC), so there's hardly a queue to wait in. The strategy still loses about 1.5 bp of everything it trades there, and for the same reason: 84% of the volume it gets filled on comes from sweeps. ETH sits in between.

**How much is speed worth?** The same strategy with 1, 10, 50 and 200 ms between deciding and the order arriving, risk-averse fills, same 16 hours:

| latency | BTC traded | BTC P&L (bp) | SOL traded | SOL P&L (bp) | SOL fill value at the moment of the fill |
|---:|---:|---:|---:|---:|---:|
| 1 ms | 171 | −1.46 | 23,956 | −1.33 | +0.47 bp |
| 10 ms | 162 | −1.47 | 24,529 | −1.35 | +0.41 bp |
| 50 ms | 132 | −1.49 | 24,865 | −1.37 | +0.26 bp |
| 200 ms | 83 | −1.55 | 21,845 | −1.40 | +0.13 bp |

Speed buys two things. In BTC, where the best price moves constantly, a slow quote spends more of its life at a price the market has already left, so at 200 ms the strategy trades half what it does at 1 ms. And each fill is a little better at the moment it happens: in SOL a 1 ms fill is worth 0.47 bp against 0.13 bp at 200 ms. What speed doesn't buy is an edge. Even at 1 ms this strategy loses well over 1 bp of everything it trades, because a second later its fills are the ones that went against it. Being fast makes a good strategy better; it doesn't make a bad one good.

### Catching spoofing, and measuring how well

Spoofing is posting a large order you never mean to fill, so the price leans your way, then cancelling it before anyone can trade against it. It's illegal, and exchanges and banks run surveillance to catch it. In a price-level feed it leaves a footprint: a lot of size appears near the best price and disappears again within a second or two, without trading.

`surveillance.hpp` flags exactly that. The hard part is knowing whether it works, because real data has no answer key: nobody labels which walls were spoofs. So `surveil` plants walls with known answers into the real 2026 book and scores the detector on them. Planted spoofs are pulled after 50 ms to 1.5 s, planted decoys stay up for 10 to 60 s, and sizes run from half the alert threshold to four times it. Planted size is kept in an overlay, so real updates at the same price still change the real part of the level.

16 hours, 200 planted spoofs and 200 decoys per market, December 5, 2026:

| market | flag at | spoofs caught (above threshold) | below threshold flagged | decoys flagged | real alerts per hour |
|---|---:|---:|---:|---:|---:|
| BTC-USD | $250k | 139 / 139 | 0 / 61 | 0 | 25 |
| ETH-USD | $100k | 137 / 139 | 0 / 61 | 0 | 13 |
| SOL-USD | $50k | 117 / 139 | 0 / 61 | 0 | 85 |

Of the 24 misses, 23 have the same cause: real traders added or cancelled orders at the same price while the planted wall was up. A level feed only shows the total at each price, so a real order joining can hide the pull, and that's what happened. SOL's book is busier at each price relative to the threshold, so it happens more there. The one other miss is a SOL wall at a price nobody else touched while it was up; I haven't tracked down yet why it slipped through. Telling the two apart needs order-by-order data, which for 2026 sits behind exchange accounts.

What this table does and doesn't show: the plants are drawn inside the detector's own limits. Spoofs are pulled within 1.5 s and the detector looks for pulls within 2 s; they sit within 0.8 of its distance limit; decoys stay up for 10 s or more. So the table checks that the book, the overlay and the detector work together on real data, and the 0 of 61 below the threshold is true by construction. It doesn't measure how the rule would fare against spoofers who behave differently (layered orders, partial pulls, walls that stay up for three seconds), and it's one seed.

The "real alerts" are genuine walls of that size that came and went inside two seconds. Without knowing whose orders they were, they're leads, not findings, which is also how surveillance works at a bank: the system raises the alert and a person looks at the account behind it.

### Surviving a crash

An exchange can't lose an order it has acknowledged, and it can't stop for long. The way the big venues manage both is a sequencer and a write-ahead journal: every incoming command gets a sequence number and goes onto the log *before* the matching engine sees it. Matching is deterministic, so any engine that applies the same log in the same order ends up in exactly the same state. A backup that follows the log is a live copy of the primary, and if the primary dies the log tells the backup everything.

`journal.hpp` is that log: fixed 48-byte records, each with a CRC so a reader can tell a complete record from one a writer died in the middle of, written in batches with one `fdatasync` per batch (group commit). Only one writer can have it open: the file is locked, the kernel drops the lock when a process dies, and a backup that tried to take over from a primary that is still alive is refused. `replica.hpp` drives an engine from it and folds every event it produces into a running hash, which turns "the backup is an exact copy" into something you can check.

`failover` runs the drill with real processes. A primary takes 2 million orders, journaling and matching each one. A backup process tails the journal. Partway through, the primary gets `SIGKILL`. The backup applies whatever reached the log, cuts off a torn last record if there is one, and carries on as the primary until the session is done. Then an auditor replays the final journal from scratch with a fresh engine and compares hashes:

| primary killed after | orders it got onto the log | takeover | checkpoints agreeing | final state |
|---:|---:|---:|---:|---|
| 50 ms | 256 | 7.9 ms | none yet | identical |
| 400 ms | 19,456 | 10.8 ms | 1 / 1 | identical |
| 1.1 s | 59,392 | 8.8 ms | 5 / 5 | identical |
| 2.6 s | 145,152 | 8.6 ms | 14 / 14 | identical |
| 6 s | 343,040 | 8.7 ms | 34 / 34 | identical |

Takeover is the time from the kill to the backup accepting orders; the first of those is safely on disk about 4.6 ms later. The final state hash is the same however early or late the primary dies, which is the whole point: the outcome depends on the log, not on which machine happened to be running.

What the journal costs, for a million orders on my laptop (WSL2, so the disk is virtual and an `fdatasync` takes about 1.5 ms):

| | orders/s |
|---|---:|
| matching only | 8.1 M |
| journaled, not synced | 4.6 M |
| journaled, synced every 64 | 0.04 M |
| journaled, synced every 256 | 0.16 M |
| journaled, synced every 1,024 | 0.55 M |
| replaying the journal | 5.2 M |

Syncing to disk is by far the most expensive thing here, and batching is the only lever: the cost per sync barely changes with its size. Real venues avoid paying it on every batch by acknowledging once the record is in the memory of a second machine instead, and syncing in the background.

**Over the network.** In `failover` the backup reads the primary's journal file directly, which is the simplest way to show determinism, but it means both share a disk. `replicate` is the real arrangement. The primary ships every journal record over TCP to a backup process that keeps its own journal in its own directory and tells the primary how far that journal is safely on disk. When the primary is killed, nobody tells the backup: it notices the connection drop and takes over from its own journal. There are two ways to decide when an order counts as accepted:

- **async**: once it's on the primary's disk. Fast, but an order accepted just before a crash may not have reached the backup.
- **sync**: once it's on both disks. Nothing accepted can be lost, but every batch waits for a round trip and the backup's sync.

Localhost is faster than any disk, which flatters async, so `--link-us` adds a delay each way to stand in for a longer link. Throughput, 300,000 orders, no crash:

| delay each way | async | sync |
|---|---:|---:|
| none (same machine) | 103 k orders/s | 87 k orders/s |
| 0.5 ms (another building) | 105 k orders/s | 72 k orders/s |
| 5 ms (another city) | 101 k orders/s | 18 k orders/s |

Then the crashes: for each mode and distance, the primary is killed eight times, spread from 20% to 80% of the way through a 200,000-order session (the kill is triggered by how many orders it has accepted, not by a timer, so it lands at the same point on a fast disk and a slow one):

| delay each way | crashes where async lost accepted orders | where sync did | backup taking orders after the kill | final state identical to the auditor's replay |
|---|---|---|---|---|
| none | 0 of 8 | 0 of 8 | 10 to 15 ms | 16 of 16 |
| 0.5 ms | 0 of 8 | 0 of 8 | 9 to 14 ms | 16 of 16 |
| 5 ms | 0 of 8 | 0 of 8 | 5 to 14 ms | 16 of 16 |
| 20 ms | **8 of 8** (480 orders on average) | 0 of 8 | 6 to 14 ms | 16 of 16 |

Async doesn't care how far away the backup is, until the crash. It loses orders once the link takes longer than the primary's own disk: a record is shipped the moment it's written, so if it reaches the backup before the primary's sync finishes, nothing is lost. My laptop's virtual disk takes about 1.5 ms to sync, which is why async survived up to 5 ms here; on CI's faster disk it already lost a batch at 0.5 ms. Sync never loses one, in any of the 32 crashes, and pays for that in throughput as the distance grows. (These crash runs shared the laptop with a GPU training job, so their takeover times are a few milliseconds slower than in the quieter single runs. The delay is also simulated inside the sending process, so a crash loses whatever was still "on the wire", which on a real cable would still arrive: the async losses are a worst case.)

One limit remains: `SIGKILL` kills a process, not a machine. Anything already handed to the kernel survives it, so these runs never produced a torn record on disk. The unit tests plant one instead and check it gets cut off.

### Does the order book predict the next few seconds?

The Python bindings hand the C++ replay's output to NumPy, which makes it easy to ask research questions of the 2026 recordings. A classic one: when far more size is waiting to buy than to sell near the price, does the price tend to rise next? `analysis/imbalance.py` builds features once a second (resting size within 1 to 25 bp of the mid on each side, buying versus selling over the last 1, 5 and 30 seconds, recent returns, the spread), then predicts the mid's move over the next 1, 5 and 30 seconds. It trains on the first 70% of the recording and tests on the last 30%, in time order and never shuffled, so the future can't leak into training.

![Next-5-second move by decile of two order-book signals](assets/imbalance.png)

Out of sample, 16 hours on December 5, 2026 (tested on the last 30%, about five hours), with a linear (ridge) model:

| | ahead | rank correlation | direction right | always the more common direction | last second's move reverses | strongest 10% of signals capture |
|---|---:|---:|---:|---:|---:|---:|
| BTC-USD | 1 s | 0.13 | 55.1% | 50.2% | 48.5% | 0.89 bp |
| | 5 s | 0.08 | 53.1% | 49.1% | 48.9% | 1.96 bp |
| | 30 s | −0.04 | 49.4% | 52.5% | 50.1% | −2.20 bp |
| SOL-USD | 1 s | 0.16 | 56.9% | 50.5% | 47.5% | 1.11 bp |
| ETH-USD | 1 s | 0.09 | 53.1% | 49.9% | 48.0% | 0.56 bp |

"Direction right" counts only the seconds where the mid moved: 1% of BTC's seconds and 19% of SOL's had no move and are left out. The two columns after it are rules with no model at all, scored on the same seconds, to show what a hit rate is worth: always betting on whichever direction was more common in training, and betting that the last second's move reverses (scored on the seconds after one that moved). The full output, both models, all three horizons and markets, is what `analysis/imbalance.py` prints.

What it says:

- **The signal is real, and small.** At one second the model beats both simple rules by 3 to 5 points in every market. The rules themselves sit near a coin toss: the more common direction wins about 50% of the time, and the last move reverses slightly less than half the time (47.5 to 48.5%), so betting it continues gets 51.5 to 52.5%. Size waiting within 5 bp of the price lines up neatly with the next move in all three markets (left chart), while recent aggressive buying is mostly noise (right chart), apart from BTC's very strongest buying. I haven't measured which features carry the model by taking them out one at a time, so the chart is the evidence for "resting size", not a test of it.
- **It's gone within seconds.** Strongest at one second, weaker at five, nothing at thirty.
- **Small samples flatter.** My first run, on two hours of December 4, called 63% of BTC's next-second moves. Sixteen hours says 55%. Same code, more data, a smaller and more believable number.
- **Boosted trees don't beat the linear model.** On two hours they did clearly worse (BTC, 1 s: 0.16 against 0.25); on sixteen they tie it at one second and do no better further out. They find patterns in the training period that don't come back.
- **It doesn't pay to trade on it directly.** Acting on BTC's strongest 10% of signals (the cut-off set on the training period) catches about 0.9 bp of move, mid to mid. Taking it means crossing the spread, 0.25 bp on average for BTC, and paying a fee on the way in and out, so it only breaks even if the fee is under about (0.89 − 0.25) / 2 ≈ 0.3 bp per side, far under what exchanges charge takers. Signals like this earn their keep inside other strategies, like deciding when a market maker should step back, rather than on their own.

### A market full of bots, and you

`agents.hpp` runs a whole market on the matching engine. Underneath it is a fair value that moves the way a stock's should: small random steps, a news jump now and then, and volatility that drifts between calm and busy spells. Only one bot can see it. Everyone else has to work it out from the book and the trades:

- **market makers** quote both sides around an estimate that every aggressive trade nudges (order flow carries information, as in Kyle's model), lean against their inventory, and step back after being hit hard
- **noise traders** buy and sell for reasons unrelated to price
- **momentum traders** buy after rises and sell after falls
- **the informed trader** knows the fair value and trades harder the further the price is from it

A simulated hour takes about a tenth of a second. Over 20 one-hour runs, money flows the way market-microstructure theory says it should:

| trader | median P&L per hour | profitable in |
|---|---:|---:|
| informed | +$128,642 | 18 of 20 runs |
| market makers | +$4,326 | 15 of 20 |
| momentum | −$19,625 | 2 of 20 |
| noise | −$100,340 | 2 of 20 |

To check that the price it produces behaves like a real one, `stylized.hpp` measures the statistical fingerprints real markets share, and `agent_sim` puts them next to the same numbers for real 2026 bitcoin:

| one-second returns | bot market (median of 20) | BTC-USD, 16 hours on Dec 5 2026 |
|---|---:|---:|
| excess kurtosis (fat tails) | 25.5 | 22.9 |
| autocorrelation of returns, lag 1 | 0.13 | 0.06 |
| autocorrelation of size of moves, lag 1 | 0.19 | 0.29 |
| autocorrelation of size of moves, lag 30 s | 0.09 | 0.21 |

Fat tails and volatility clustering both show up, and returns are close to unpredictable, though the bots are still a bit slower than a real market to absorb news, and real bitcoin's busy spells last longer than theirs. These are in-sample numbers: the bots were tuned against these same BTC statistics, so matching them is what the calibration aimed for, not an independent test. The two columns also rest on very different amounts of data (3,599 one-second returns per bot hour against 57,970 for BTC), and kurtosis in particular is noisy on small samples. Getting here took four rounds of calibration, each fixing something the numbers exposed. The first version had makers chasing the order flow off their own mid, which made prices trend (autocorrelation 0.56). The next let the price wander 2 to 7% from fair value, because one capital-limited informed trader couldn't undo what the noise traders pushed in. That's a real effect, known as the limits of arbitrage, and it still shows: in a quarter of runs the price sits more than 1.7% from fair value on average.

![A round against the bots, ending with the reveal](assets/play.webp)

The **Play** page compiles the whole thing to WebAssembly (about 65 KB, JavaScript glue included) and drops you into it for three minutes. Trade with the keyboard or by clicking prices in the book. When the round ends, the dashed line shows what the stock was worth all along, and the page splits your result into the edge of your trades at the moment you made them and what holding the position did afterwards, then tells you which kind of trader you lost to.

### The bot lab

The **Bot lab** page lets you write your own bot in JavaScript and run it against the others on the C++ engine, in the browser. It is called every 100 ms with the order book, the trades since the last call and its own orders, each with the number of shares ahead of it in the queue.

A bot can be run as often as you like on 40 practice markets. The exam uses 200 others. How the starter bots do, in dollars of profit per five-minute market, with 95% ranges:

| bot | practice (40 markets) | exam (200 markets) |
|---|---:|---:|
| quotes 3 cents from the middle, leans against its position | +645 (576 to 714) | +616 (581 to 651) |
| simple market maker (the one the page opens with) | +83 (−76 to 242) | +143 (66 to 220) |
| book reader: follows the balance of waiting shares | +77 (−157 to 310) | −259 (−351 to −167) |
| trend follower | −1,633 (−1,961 to −1,305) | −1,548 (−1,677 to −1,419) |

The first one isn't on the page; it is there to show that a better bot than the starters exists. The book reader is the reason for the exam: in practice it looks as good as the market maker.

- **Profit is counted at the hidden fair value**, not the last price, so a bot can't look good by pushing the price around. It splits exactly into what each trade won or lost when it was made, and what holding the position did afterwards.
- **Both bots in a comparison get the same fair value path.** It has its own random numbers, so nothing a bot does can change it. I expected this to make differences between bots much less noisy, and for these bots it didn't: their profit comes from their own trades, not from where the price went.
- **The stock is easier than the one on the Play page**: two market makers quoting wider, instead of three. With three, no bot I tried made money, including a copy of the built-in market makers' own rules, because they were always first in the queue.
- **Someone else's bot can't do harm.** The code runs in a worker with its own Content-Security-Policy that allows no connections. I checked with a bot that tried nine ways to reach a second server, which saw none of them. A bot stuck in a loop is stopped after six seconds, and a bot from a link doesn't run until you press the button.

What it leaves out: orders arrive instantly, there are no fees, and there is no public leaderboard, because scores computed in the visitor's browser could be made up.

### Fuzzing

Code that parses data from outside has to survive anything it's sent, not just what the exchange normally sends. `fuzz/` has three targets in libFuzzer's standard form: raw bytes as an ITCH stream applied to real order books, raw bytes as Coinbase recording lines through the A/B reader, and raw bytes decoded as orders, cancels and modifies for the matching engine, with the book checked after every one (never crossed, every level holding size, no trade worse than the taker's limit). CI builds them with clang and runs each for a minute with AddressSanitizer and UndefinedBehaviorSanitizer on every push: in one CI run that came to about 4.6 million ITCH inputs, 1.3 million Coinbase inputs and 1.1 million engine command streams, about 7 million in all.

It found one real bug straight away: a price string with twenty-odd digits overflowed the fixed-point parser. Coinbase never sends one, but in C++ a signed overflow isn't merely a wrong answer, it's undefined behaviour. `parse_fixed` now checks before every multiply and refuses numbers that don't fit, and the input that broke it stays in the fuzz corpus.

```sh
cmake -S . -B build-fuzz -G Ninja -DCMAKE_CXX_COMPILER=clang++ -DTICKFORGE_FUZZ=ON
cmake --build build-fuzz && ./build-fuzz/fuzz_coinbase -max_total_time=60 fuzz/corpus/coinbase
```

(With GCC the same targets build against `fuzz/driver.cpp`, a plain random mutator, as a smoke test.)

## Building

Needs a C++20 compiler, CMake, Ninja and zlib. Everything else is vendored (doctest, simdjson). Release builds are tuned for the CPU they are built on; add `-DTICKFORGE_NATIVE=OFF` for a binary that has to run elsewhere.

```sh
cmake -S . -B build -G Ninja
cmake --build build
./build/tests          # 52 test cases, ~2.5 million assertions
./build/failover       # the crash drill, shared journal
./build/replicate      # the crash drill over TCP, async and sync
./build/bench_match
./build/bench_compare  # against a std::map + std::list book
```

Replaying Nasdaq data (the sample files are at `emi.nasdaq.com/ITCH/`):

```sh
./build/itch_replay 01302019.NASDAQ_ITCH50.gz --book AAPL --until 10:30:00
./build/itch_replay 01302019.NASDAQ_ITCH50.gz --export AAPL,AMD --out web/public/data
```

Recording and replaying Coinbase:

```sh
node scripts/record_coinbase.mjs BTC-USD,ETH-USD,SOL-USD data/coinbase
./build/cb_replay data/coinbase/*.jsonl.gz
./build/backtest --product SOL-USD --qty 0.75 --max-inv 7.5 data/coinbase/*.jsonl.gz
```

Python, for research (the extension builds next to `python/tickforge/__init__.py`):

```sh
python3 -m venv .venv && .venv/bin/pip install pybind11 numpy scikit-learn matplotlib
cmake -S . -B build-py -G Ninja -DTICKFORGE_PYTHON=ON -DPython_EXECUTABLE=.venv/bin/python       -Dpybind11_DIR=$(.venv/bin/python -m pybind11 --cmakedir)
cmake --build build-py --target _tickforge
.venv/bin/python analysis/imbalance.py data/coinbase/*.jsonl.gz
```

The bot market:

```sh
./build/agent_sim --minutes 60 --seed 1 --real data/coinbase/*.jsonl.gz
```

The terminal and the play page (rebuilding the WebAssembly needs [Emscripten](https://emscripten.org); a built copy is checked in):

```sh
scripts/build_wasm.sh                     # optional
cd web && npm install && npm run dev      # overview at /, the terminal at /live.html (?s=ETH-USD, ?s=SOL-USD), the game at /play.html, the bot lab at /lab.html
npm test                                  # the bot lab's runner, on the real engine
```

## How it's put together

```
include/tickforge/
  types.hpp            prices as integers (1/10,000 of a dollar), sides, order types
  id_map.hpp           open-addressing hash map from order id to slot
  order_book.hpp       per-order book: pooled orders, FIFO lists per price level
  matching_engine.hpp  price-time matching, templated on a listener for events
  itch.hpp             zero-copy ITCH 5.0 decoder
  level_book.hpp       per-price book for feeds that only publish level totals
  coinbase.hpp         simdjson reader for the Coinbase recordings
  queue_sim.hpp        simulated orders with queue position, latency and post-only
  surveillance.hpp     flash-liquidity (spoofing footprint) detector
  journal.hpp          write-ahead command log with CRCs and group commit
  replica.hpp          an engine driven by the journal, with a state hash
  agents.hpp           the bot market
  stylized.hpp         fat tails, volatility clustering and friends, from a price series
tools/                 itch_replay, cb_replay, backtest, surveil, agent_sim, failover, replicate
python/                bindings: replay and the bot market into NumPy
analysis/              research scripts on the recordings
fuzz/                  fuzz targets, seeds, and a driver for compilers without libFuzzer
wasm/                  the bot market's interface for the browser
web/                   the terminal (TypeScript, Canvas 2D, no framework)
```

A few decisions that mattered:

- **No floating point for prices or sizes, anywhere.** Prices are integers in 1/10,000 of a dollar, crypto sizes are integers in 1/100,000,000 of a coin, and decimal strings from JSON are parsed straight into those. Exchanges work this way for a reason: 0.1 + 0.2 is not 0.3 in floating point.
- **The best price lives at the back of each side's array**, so the common case, something happening at or near the touch, touches the end of a vector instead of shifting the whole thing.
- **Orders live in a pool and link to each other by index**, not by pointer, so a level's queue is a doubly linked list inside one contiguous block of memory, and the pool grows by doubling without invalidating anything.
- **The engine is a template over its listener**, so trade and cancel callbacks inline into the matching loop rather than going through virtual calls.

## Things that went wrong

**Books that crossed for no reason.** The first full ITCH replay reported a few hundred moments where a stock's best bid was above its best ask, which can't happen on a working exchange. I assumed a parsing bug and spent a while on the replace and execute paths before noticing they all came from three tickers (EYEN, DLPN, PHUN). They were halted that day, and during a halt orders queue up without matching, so the book is allowed to cross. The replay now tracks each stock's trading state and only counts crosses while it is trading. That count is zero.

**Which side was the aggressor?** Coinbase's trade messages have a `side` field, and the documentation doesn't say clearly whether it's the buyer who crossed the spread or the resting order. Getting it backwards would flip every colour in the terminal and every markout in the backtest. I checked it against the live book: trades marked SELL print at the ask about three times as often as at the bid, so `side` is the resting order, the same convention as ITCH.

**2026 order-level data isn't free.** I wanted the same order-by-order detail for 2026 that Nasdaq's 2019 sample has. Coinbase and Kraken both moved their order-level channels behind authentication, so the public data is per price level, not per order. That's why there are two books in here: `order_book.hpp` for ITCH, which names every order, and `level_book.hpp` for the crypto feeds, which only publish totals. It's also why the backtester has to model queue position instead of reading it off the feed.

**Two recorders, one file.** Switching the recorder to two connections, I meant to stop the old one first. The command that was supposed to find its process id silently came out empty in the shell I ran it through, so for half a minute two recorders appended two gzip streams to the same hourly file and interleaved them. It also turned out a stopped recorder could exit before its last block reached the disk, which hides everything after it from a reader. The recorder now takes a lock (a second one refuses to start) and waits for its file to close before exiting, `scripts/salvage_gz.py` recovers what can be read from a damaged file, and about 30 seconds of December 4 are gone.

**The laptop is not a server.** Two connections protect against Coinbase dropping one, not against the machine they run on going away. Windows Update restarted my laptop twice: once on December 4 (16:02 to 20:21 UTC lost) and once on December 5 at 16:06 UTC, which is why the longest clean recording here is 16 hours rather than a full day. Anyone running this for real should put the recorder on a small always-on server.

**The engine was slower than it should have been, twice over.** The first `bench_compare` run had this engine *behind* the textbook one on the median (171 ns against 130). Splitting the time by kind of operation pointed at the order-id hash map. Two things were wrong. It was sized for the order pool's capacity, 4 million, which made the table 128 MB, so orders alive at the same moment sat far apart and nearly every lookup missed the cache. And deletes left tombstones, which an exchange produces constantly, so once the table was right-sized it rehashed itself every couple of hundred thousand deletes, stalling for milliseconds. The map is now sized for the orders resting at once (an 8 MB table that fits in cache) and deletes shift the rest of the probe run back instead of leaving tombstones. Median 171 to 110 ns, throughput 8.8 to about 13 million a second, and the event stream is bit-for-bit the same as before.

**One colour scale doesn't fit every market.** The first heatmap used a fixed scale. AAPL looked great, and AMD, a $22 stock with an enormous book, was solid amber from top to bottom. The terminal now calibrates per market: the median resting size sits mid-ramp and the largest walls reach white.

## License

MIT
