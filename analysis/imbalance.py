"""Does the order book predict the next few seconds? A test on recorded 2026 Coinbase data.

The idea is old and simple: if far more size is waiting to buy than to sell near the price,
or buyers have been crossing the spread more than sellers, the price tends to tick up next.
This measures how much that holds on real data, out of sample, and whether it is worth
anything after the cost of trading on it.

    .venv/bin/python analysis/imbalance.py data/coinbase/*.jsonl.gz

Writes assets/imbalance.png and prints the numbers the README quotes.
"""
import os
import pathlib
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np
from sklearn.ensemble import HistGradientBoostingRegressor
from sklearn.linear_model import Ridge
from scipy.stats import spearmanr  # sklearn depends on scipy, so it's there

root = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / "python"))
import tickforge  # noqa: E402

HORIZONS = [1, 5, 30]  # seconds ahead


def features(s):
    """One row per second; nothing in a row looks past that second."""
    mid = (s["bid"] + s["ask"]) / 2
    bid, ask = s["bid_depth"], s["ask_depth"]
    depth_imb = (bid - ask) / np.maximum(bid + ask, 1e-12)  # one column per band
    cols, names = [], []
    for k, b in enumerate(s["bands_bps"]):
        cols.append(depth_imb[:, k])
        names.append(f"depth imbalance {b:g} bp")
    buy, sell = s["buy_volume"], s["sell_volume"]
    for w in (1, 5, 30):
        kb = np.convolve(buy, np.ones(w), "full")[: len(buy)]
        ks = np.convolve(sell, np.ones(w), "full")[: len(sell)]
        cols.append((kb - ks) / np.maximum(kb + ks, 1e-12))
        names.append(f"flow imbalance {w}s")
    logmid = np.log(mid)
    for w in (1, 5, 30):
        r = np.zeros_like(logmid)
        r[w:] = (logmid[w:] - logmid[:-w]) * 1e4
        cols.append(r)
        names.append(f"return last {w}s")
    cols.append((s["ask"] - s["bid"]) / mid * 1e4)
    names.append("spread bp")
    return np.column_stack(cols), names, mid


def future_returns(mid, t_ms, h):
    """Mid move over the next h seconds, in basis points (NaN where it runs off the end or
    across a hole in the recording)."""
    out = np.full(len(mid), np.nan)
    out[:-h] = (np.log(mid[h:]) - np.log(mid[:-h])) * 1e4
    out[:-h][(t_ms[h:] - t_ms[:-h]) != h * 1000] = np.nan
    return out


def whole_history(t_ms, w):
    """Rows whose last w seconds are all there (no hole in the recording inside the window)."""
    ok = np.zeros(len(t_ms), dtype=bool)
    ok[w:] = (t_ms[w:] - t_ms[:-w]) == w * 1000
    return ok


def hit_rate(pred_sign, y):
    """Share of seconds where the predicted direction was right, among those that moved."""
    moved = (y != 0) & (pred_sign != 0)
    return np.mean(pred_sign[moved] == np.sign(y[moved])), moved


def evaluate(product, files):
    s = tickforge.book_series(files, product, 1000)
    X, names, mid = features(s)
    t_ms = s["t_ms"]
    warm = 30  # the 30-second windows need 30 seconds of history
    n = len(mid)
    usable = whole_history(t_ms, warm)  # all False for the first 30 s and after any hole
    split = warm + int((n - warm) * 0.7)  # train on the first 70%, test on the rest, in time order
    res = {"product": product, "seconds": n, "holes": int(s["holes"]), "names": names}
    last1 = X[:, names.index("return last 1s")]
    for h in HORIZONS:
        y = future_returns(mid, t_ms, h)
        rows = usable & ~np.isnan(y)
        tr = np.arange(warm, split - h)  # train labels must not reach into the test period
        te = np.arange(split, n - h)
        tr, te = tr[rows[tr]], te[rows[te]]
        # two rules that use no model, to say what a hit rate is worth: always bet the
        # direction that was more common in training, and bet the last second's move reverses
        # (on a book with a wide tick, the mid bouncing between bid and ask does a lot of that)
        up_share = np.mean(y[tr][y[tr] != 0] > 0)
        majority, _ = hit_rate(np.full(len(te), 1.0 if up_share >= 0.5 else -1.0), y[te])
        reversal, rev_rows = hit_rate(-np.sign(last1[te]), y[te])
        res[(h, "majority")] = majority
        res[(h, "reversal")] = reversal
        res[(h, "reversal_share")] = np.mean(rev_rows[y[te] != 0])
        res[(h, "zero_share")] = np.mean(y[te] == 0)
        models = {
            "ridge": Ridge(alpha=1.0),
            "boosted trees": HistGradientBoostingRegressor(max_iter=200, learning_rate=0.05, max_leaf_nodes=15),
        }
        for name, model in models.items():
            model.fit(X[tr], y[tr])
            p = model.predict(X[te])
            ic = spearmanr(p, y[te]).correlation
            moved = y[te] != 0
            hit = np.mean(np.sign(p[moved]) == np.sign(y[te][moved]))
            # a taker who trades only on the strongest 10% of signals, in their direction:
            # the average move they capture is the most they could pay to trade and break even.
            # The cut-off comes from the training period, so the test period doesn't set it.
            cut = np.quantile(np.abs(model.predict(X[tr])), 0.9)
            strong = np.abs(p) >= cut
            capture = np.mean(np.sign(p[strong]) * y[te][strong])
            res[(h, name)] = {"ic": ic, "hit": hit, "capture_bp": capture, "test_n": len(te)}
        res[(h, "abs_move")] = np.nanmean(np.abs(y[te]))
        res[(h, "spread_bp")] = np.mean(X[te, names.index("spread bp")])
    # for the chart: next-5s move by decile of the two simplest signals, on the test period,
    # relative to the period's average move so a drifting market doesn't shift every curve
    y5 = future_returns(mid, t_ms, 5)
    te = np.arange(split, n - 5)
    te = te[usable[te] & ~np.isnan(y5[te])]
    drift = np.mean(y5[te])
    for col in ("depth imbalance 5 bp", "flow imbalance 5s"):
        x = X[te, names.index(col)]
        edges = np.quantile(x, np.linspace(0, 1, 11))
        idx = np.clip(np.searchsorted(edges, x, side="right") - 1, 0, 9)
        res[("deciles", col)] = [np.mean(y5[te][idx == d]) - drift for d in range(10)]
    return res


def main():
    files = sorted(sys.argv[1:]) or sorted(str(p) for p in (root / "data/coinbase").glob("*.jsonl.gz"))
    results = [evaluate(p, files) for p in ("BTC-USD", "ETH-USD", "SOL-USD")]

    for r in results:
        print(f"\n{r['product']}: {r['seconds']} seconds ({r['seconds'] / 3600:.1f} h, {r['holes']} recording holes skipped),"
              " tested on the last 30%")
        print(f"  {'ahead':>6} {'model':>14} {'rank corr':>10} {'direction':>10} {'top-10% capture':>16} {'avg |move|':>11} {'spread':>7}"
              f" {'majority':>9} {'reversal':>9}")
        for h in HORIZONS:
            for m in ("ridge", "boosted trees"):
                q = r[(h, m)]
                print(f"  {h:>5}s {m:>14} {q['ic']:>10.3f} {q['hit'] * 100:>9.1f}% {q['capture_bp']:>13.2f} bp"
                      f" {r[(h, 'abs_move')]:>8.2f} bp {r[(h, 'spread_bp')]:>5.2f}"
                      f" {r[(h, 'majority')] * 100:>8.1f}% {r[(h, 'reversal')] * 100:>8.1f}%")
        print("  direction: share of test seconds where the model called the sign of the move right, among the seconds"
              " where the mid moved (" + ", ".join(f"{h}s: {r[(h, 'zero_share')] * 100:.0f}% did not move" for h in HORIZONS) + ")")
        print("  majority: always bet the direction more common in training. reversal: bet the last 1 s move reverses"
              " (only after seconds that moved: " + ", ".join(f"{h}s: {r[(h, 'reversal_share')] * 100:.0f}% of moves" for h in HORIZONS) + ")")

    # chart: average next-5-second move against signal decile, per market
    fig, axes = plt.subplots(1, 2, figsize=(10, 3.8), sharey=True)
    colors = {"BTC-USD": "#e2b04a", "ETH-USD": "#5b8def", "SOL-USD": "#35c2a6"}
    for ax, col, title in zip(axes, ("depth imbalance 5 bp", "flow imbalance 5s"),
                              ("Resting size within 5 bp: bid vs ask", "Aggressive buying vs selling, last 5 s")):
        for r in results:
            ax.plot(range(1, 11), r[("deciles", col)], marker="o", ms=4, lw=1.8,
                    color=colors[r["product"]], label=r["product"])
        ax.axhline(0, color="#999", lw=0.8)
        ax.set_title(title, fontsize=11)
        ax.set_xlabel("signal decile (1 = most sell-side, 10 = most buy-side)")
        ax.set_xticks(range(1, 11))
        ax.spines[["top", "right"]].set_visible(False)
    axes[0].set_ylabel("next-5 s mid move vs average (bp)")
    axes[0].legend(frameon=False, fontsize=9)
    fig.tight_layout()
    out = pathlib.Path(os.environ.get("IMBALANCE_PNG", root / "assets" / "imbalance.png"))
    fig.savefig(out, dpi=150)
    print(f"\nwrote {out}")


if __name__ == "__main__":
    main()
