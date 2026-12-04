"""Recovers what can be read from a damaged recording and writes it out as a clean file.

A .jsonl.gz recording can be damaged two ways: a gzip member cut short (a writer killed
before its last block reached the disk), or two writers interleaving their streams. A
normal reader stops at the first bad byte and never sees anything after it. This walks
the file member by member: it decompresses as far as each one goes, keeps every complete
line, then searches for the next gzip header and carries on from there.

    python3 scripts/salvage_gz.py data/coinbase/2026-12-04T11.jsonl.gz [out.jsonl.gz]

Without an output path the result replaces the input (the original is kept as .damaged).
"""
import gzip
import json
import os
import sys
import zlib

src = sys.argv[1]
dst = sys.argv[2] if len(sys.argv) > 2 else src + ".salvaged"
data = open(src, "rb").read()
MAGIC = b"\x1f\x8b\x08"

lines, members, broken = [], 0, 0
pos = 0
while True:
    pos = data.find(MAGIC, pos)
    if pos < 0:
        break
    d = zlib.decompressobj(16 + zlib.MAX_WBITS)
    out = bytearray()
    try:
        # feed in chunks so a member that breaks partway still yields what came before
        i = pos
        while i < len(data) and not d.eof:
            out += d.decompress(data[i : i + 65536])
            i += 65536
        ok = d.eof
    except zlib.error:
        ok = False
    members += 1
    broken += not ok
    text = bytes(out).decode("utf-8", "replace").split("\n")
    if not ok or (text and text[-1]):
        text = text[:-1]  # the last line may be cut off
    for line in text:
        if not line:
            continue
        try:
            json.loads(line)  # interleaved streams can splice two lines together
        except ValueError:
            continue
        lines.append(line)
    # a complete member ends exactly where the next one starts; otherwise look past this header
    pos = pos + 1 if not ok else len(data) - len(d.unused_data)

# lines from the different members are in time order within each member; keep it overall
lines.sort(key=lambda l: json.loads(l)["t"])
with gzip.open(dst, "wt", compresslevel=6) as f:
    for line in lines:
        f.write(line + "\n")
print(f"{src}: {members} gzip members ({broken} damaged), {len(lines)} lines recovered -> {dst}")
if len(sys.argv) <= 2:
    os.replace(src, src + ".damaged")
    os.replace(dst, src)
