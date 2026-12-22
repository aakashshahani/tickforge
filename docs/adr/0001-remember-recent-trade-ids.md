# 1. How the A/B reader recognises a trade it already has

Date: 2026-12-21

## Problem

Both lines deliver every trade, and the reader kept a trade only if its id was above the highest seen
for that market. If line A skipped trade 100 and delivered 101 first, then trade 100 from line B was
taken for a duplicate and dropped, which is the case the second line exists for.

## Options

1. **Highest id seen** (before): tiny, but loses late trades.
2. **A set of every id seen**: right, but grows for as long as the recorder runs.
3. **A sliding window of recent ids as a bitmap**: fixed memory. IPsec uses the same idea to reject
   replayed packets. Chosen, with 65,536 ids (8 KB) per market.

## Consequences

- A late trade is kept, and counted as late. A trade more than 65,536 ids behind is still dropped.
- Late trades reach the output after newer ones, so anything that needs strict order must sort by id.
- On three hours of recordings (1,360,811 trades) old and new give the same output, with no late
  trade. This removes a way to lose data; it did not change any published number.
