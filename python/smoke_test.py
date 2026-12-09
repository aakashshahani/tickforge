"""Checks the Python module on a tiny synthetic A/B recording (no real data needed).

    cd python && python smoke_test.py

The recording has two connections, a skipped message on the one being followed (so the
reader fails over to the other), and a three-hour hole in the middle. book_series must give
an uncrossed book on every row, skip the hole instead of filling it with copies of the last
book, and refuse a step that is not positive.
"""
import gzip
import json
import os
import tempfile

import numpy as np

import tickforge

PRODUCT = "BTC-USD"


def l2(t, conn, seq, kind, updates):
    return {"t": t, "c": conn, "m": {"channel": "l2_data", "sequence_num": seq, "events": [
        {"type": kind, "product_id": PRODUCT, "updates": updates}]}}


def level(side, px, qty):
    return {"side": side, "event_time": "", "price_level": f"{px:.2f}", "new_quantity": str(qty)}


def segment(t0, seconds, skip_on_a_at=None):
    """Both connections: a snapshot, then a new top of book each second (old one removed)."""
    lines, seq = [], [0, 0]
    bid = 100.00
    for conn in (0, 1):
        lines.append(l2(t0, conn, 0, "snapshot", [level("bid", bid, 1), level("offer", bid + 0.02, 1)]))
    for k in range(1, seconds + 1):
        nb = 100.00 + 0.01 * (k % 7)
        ups = [level("bid", bid, 0), level("offer", bid + 0.02, 0), level("bid", nb, 1), level("offer", nb + 0.02, 1)]
        for conn in (0, 1):
            seq[conn] += 1
            if conn == 0 and k == skip_on_a_at:
                seq[conn] += 1  # A drops a message: the reader must switch to B
            lines.append(l2(t0 + 1000 * k + 10 * conn, conn, seq[conn], "update", ups))
        bid = nb
    return lines


def main():
    t0 = 1_764_892_800_000  # a whole second
    lines = segment(t0, 60, skip_on_a_at=30) + segment(t0 + 3 * 3600 * 1000, 60)
    with tempfile.TemporaryDirectory() as d:
        path = os.path.join(d, "synthetic.jsonl.gz")
        with gzip.open(path, "wt") as f:
            for x in lines:
                f.write(json.dumps(x, separators=(",", ":")) + "\n")

        s = tickforge.book_series([path], PRODUCT, 1000)
        n = len(s["t_ms"])
        assert 100 <= n <= 125, n  # two minutes of seconds, not three hours of them
        assert (s["ask"] > s["bid"]).all(), "crossed or locked book in the series"
        assert s["holes"] == 1, s["holes"]
        dt = np.diff(s["t_ms"])
        assert (dt > 0).all()
        assert (dt == 1000).sum() == n - 2, "every step is one second except the jump over the hole"
        mid = (s["bid"] + s["ask"]) / 2
        flat = longest = 0
        for m in np.diff(mid) == 0:
            flat = flat + 1 if m else 0
            longest = max(longest, flat)
        assert longest <= 6, longest  # the mid cycles every 7 s; no stale back-fill

        for bad in (0, -5):
            try:
                tickforge.book_series([path], PRODUCT, bad)
            except ValueError:
                pass
            else:
                raise AssertionError(f"step_ms={bad} was accepted")
    print(f"ok: {n} rows, 1 hole skipped, ask > bid on every row")


if __name__ == "__main__":
    main()
