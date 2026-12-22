// The bots the lab starts you with. Each is an ordinary bot: read it, change it, race it.
export interface Template { id: string; name: string; about: string; code: string }

export const TEMPLATES: Template[] = [
  {
    id: "maker",
    name: "Simple market maker",
    about: "Offers to buy at the best bid and sell at the best ask, and leans against its position.",
    code: `// Called every 100 ms of market time.
// market: { time, bid, ask, mid, bids, asks, trades }
// me:     { position, cash, pnl, orders }, and buy, sell, bid, offer, cancel, cancelAll
const SIZE = 200;
const MAX = 1000;

function onTick(market, me) {
  // keep orders that are still at the best price, so they keep their place in the queue
  for (const o of me.orders) {
    const best = o.side === "buy" ? market.bid : market.ask;
    if (o.price !== best) me.cancel(o.id);
  }
  const has = (side) => me.orders.some((o) => o.side === side);
  if (!has("buy") && me.position < MAX) me.bid(market.bid, SIZE);
  if (!has("sell") && me.position > -MAX) me.offer(market.ask, SIZE);
}
`,
  },
  {
    id: "imbalance",
    name: "Book reader",
    about: "Buys when far more shares are waiting to buy than to sell, and the reverse.",
    code: `// If most of the waiting shares are on one side, the price often moves away from them.
const SIZE = 300;
const MAX = 1500;

function onTick(market, me) {
  if (market.time % 500 !== 0) return;
  const sum = (levels) => levels.slice(0, 3).reduce((s, [, qty]) => s + qty, 0);
  const bids = sum(market.bids);
  const asks = sum(market.asks);
  const tilt = (bids - asks) / (bids + asks); // -1 to 1

  if (tilt > 0.5 && me.position < MAX) me.buy(SIZE);
  else if (tilt < -0.5 && me.position > -MAX) me.sell(SIZE);
}
`,
  },
  {
    id: "momentum",
    name: "Trend follower",
    about: "Buys after the price rose and sells after it fell.",
    code: `const past = []; // the mid price over the last five seconds
const SIZE = 300;
const MAX = 1500;

function onTick(market, me) {
  past.push(market.mid);
  if (past.length <= 50) return;
  const move = market.mid - past.shift();
  if (market.time % 1000 !== 0) return;

  if (move > 0.04 && me.position < MAX) me.buy(SIZE);
  if (move < -0.04 && me.position > -MAX) me.sell(SIZE);
}
`,
  },
  {
    id: "nothing",
    name: "Do nothing",
    about: "Never trades, so it always makes exactly $0. A surprisingly good opponent.",
    code: `function onTick(market, me) {
}
`,
  },
];
