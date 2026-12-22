# 2. Stopping an owner from trading with itself

Date: 2026-12-22

## Problem

A firm with several strategies can have a buy and a sell that meet. The trade moves no risk but prints
volume, which regulators treat as a possible wash trade. Exchanges offer to prevent it; the engine
had no idea who owned an order.

## Decision

An order can carry an owner number, 0 meaning none. When an order meets a resting order of the same
owner, the incoming order's own setting decides:

- **CancelIncoming** (default): cancel what is left of the incoming order and stop.
- **CancelResting**: cancel the resting order and carry on matching.

A fill-or-kill order must not count its own resting orders as available, so with an owner it is checked order
by order. Without an owner it still uses the level totals.

## Where the owner is stored

In bytes that were padding, both in the resting order (still 32 bytes, two to a cache line) and in the journal
record (still 48 bytes). A backup needs the owner, or it would trade where the primary cancelled. Those journal
bytes were outside the checksum. They are mixed into it only when not zero, so they are protected and
journals written before this still read.

## Consequences

- One extra comparison per match. An order without an owner behaves exactly as before.
- With CancelIncoming, orders ahead of its own in the queue are filled first, as price-time priority requires.
- The engine trusts the owner number. Checking who may use it belongs to the gateway, which does not exist here.
- The Nasdaq replay and the browser simulation do not set owners.
