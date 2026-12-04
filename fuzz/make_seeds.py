"""Writes small, valid seed inputs for the fuzz targets into fuzz/corpus/<target>/.

All synthetic: hand-built ITCH messages (layouts from the TotalView-ITCH 5.0 spec), a few
Coinbase-style JSON lines, and random engine command streams.
"""
import json
import pathlib
import random
import struct

root = pathlib.Path(__file__).parent / "corpus"


def itch(kind, body):
    # header: type, stock locate, tracking number, 6-byte timestamp
    header = kind.encode() + struct.pack(">HH", 1, 0) + (34_200_000_000_000).to_bytes(6, "big")
    msg = header + body
    return struct.pack(">H", len(msg)) + msg


stock = b"TICK    "
streams = {
    "book": b"".join([
        itch("S", b"Q"),
        itch("R", stock + b"Q" + b"N" + struct.pack(">I", 100) + b"NC" + b"PN" + b" " * 1 + b"N" + b"N" + b"N" + b"N" + struct.pack(">I", 0) + b"N"),
        itch("H", stock + b"T" + b"\0" + b"    "),
        itch("A", struct.pack(">Q", 1) + b"B" + struct.pack(">I", 300) + stock + struct.pack(">I", 1_000_000)),
        itch("A", struct.pack(">Q", 2) + b"S" + struct.pack(">I", 200) + stock + struct.pack(">I", 1_000_100)),
        itch("A", struct.pack(">Q", 3) + b"B" + struct.pack(">I", 100) + stock + struct.pack(">I", 999_900)),
        itch("E", struct.pack(">QIQ", 1, 100, 77)),
        itch("C", struct.pack(">QIQ", 2, 50, 78) + b"Y" + struct.pack(">I", 1_000_100)),
        itch("X", struct.pack(">QI", 3, 40)),
        itch("U", struct.pack(">QQII", 2, 4, 150, 1_000_200)),
        itch("D", struct.pack(">Q", 1)),
        itch("P", struct.pack(">Q", 0) + b"B" + struct.pack(">I", 500) + stock + struct.pack(">IQ", 1_000_050, 79)),
        itch("Q", struct.pack(">Q", 10_000) + stock + struct.pack(">IQ", 1_000_000, 80) + b"O"),
    ]),
}
(root / "itch").mkdir(parents=True, exist_ok=True)
for name, data in streams.items():
    (root / "itch" / name).write_bytes(data)


def line(t, c, msg):
    return json.dumps({"t": t, "c": c, "m": msg}, separators=(",", ":"))


def l2(seq, kind, ups):
    return {"channel": "l2_data", "sequence_num": seq, "events": [{"type": kind, "product_id": "BTC-USD", "updates": [
        {"side": s, "event_time": "", "price_level": p, "new_quantity": q} for s, p, q in ups]}]}


def trades(seq, tid):
    return {"channel": "market_trades", "sequence_num": seq, "events": [{"type": "update", "trades": [
        {"trade_id": str(tid), "product_id": "BTC-USD", "price": "50123.45", "size": "0.0002", "side": "SELL", "time": ""}]}]}


ab = [
    line(1, 0, l2(0, "snapshot", [("bid", "50123.44", "0.5"), ("offer", "50123.45", "1.25")])),
    line(1, 1, l2(0, "snapshot", [("bid", "50123.44", "0.5"), ("offer", "50123.45", "1.25")])),
    line(2, 0, l2(1, "update", [("bid", "50123.44", "0")])),
    line(2, 1, l2(1, "update", [("bid", "50123.44", "0")])),
    line(3, 0, trades(2, 1001)),
    line(3, 1, trades(2, 1001)),
    line(4, 0, {"channel": "heartbeats", "sequence_num": 0, "events": []}),
    line(5, 1, l2(3, "update", [("offer", "50124.00", "3.1")])),
]
(root / "coinbase").mkdir(parents=True, exist_ok=True)
(root / "coinbase" / "ab").write_text("\n".join(ab) + "\n")
(root / "coinbase" / "single").write_text("\n".join(json.dumps({"t": 1, "m": l2(0, "snapshot", [("bid", "1.00", "2")])}).split("\n")) + "\n")

rng = random.Random(7)
(root / "engine").mkdir(parents=True, exist_ok=True)
for k in range(4):
    (root / "engine" / f"random{k}").write_bytes(bytes(rng.randrange(256) for _ in range(512)))
print("seeds written to", root)
