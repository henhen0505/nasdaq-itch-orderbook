"""Read-only scan of an ITCH 5.0 file: frame counts by type, book-message
counts per stock_locate, top-N concentration. Usage: python -I scan_itch.py <file>"""
import sys
from collections import Counter

BOOK = set(b"AFECXDU")
path = sys.argv[1]
data = open(path, "rb").read()
n = len(data)
pos = 0
types = Counter()
per_locate = Counter()
tickers = {}
first_ts = last_ts = None
frames = 0
while pos + 2 <= n:
    ln = int.from_bytes(data[pos:pos + 2], "big")
    if pos + 2 + ln > n:
        break
    if ln > 0:
        body = data[pos + 2:pos + 2 + ln]
        t = body[0]
        types[t] += 1
        frames += 1
        if ln >= 11:
            loc = int.from_bytes(body[1:3], "big")
            ts = int.from_bytes(body[5:11], "big")
            if first_ts is None:
                first_ts = ts
            last_ts = ts
            if t in BOOK:
                per_locate[loc] += 1
            elif t == ord("R") and ln >= 19:
                tickers[loc] = body[11:19].decode("ascii", "replace").strip()
    pos += 2 + ln

def hms(ns):
    s = ns / 1e9
    return f"{int(s // 3600):02d}:{int(s % 3600 // 60):02d}:{s % 60:06.3f}"

book_total = sum(per_locate.values())
print(f"bytes={n} parsed_to={pos} frames={frames}")
print(f"time span {hms(first_ts)} .. {hms(last_ts)}")
print("types:", ", ".join(f"{chr(k)}={v}" for k, v in sorted(types.items(), key=lambda kv: -kv[1])))
print(f"book messages (AFECXDU) total={book_total}, distinct locates with book msgs={len(per_locate)}")
ranked = per_locate.most_common()
for N in (5, 10, 25, 50, 100, 256, 500, 1000):
    s = sum(c for _, c in ranked[:N])
    print(f"  top {N:>4}: {s:>9} book msgs ({100 * s / book_total:5.1f}%)")
print("top 15:", ", ".join(f"{tickers.get(l, l)}={c}" for l, c in ranked[:15]))
five = {"AAPL", "MSFT", "GOOGL", "AMZN", "NVDA"}
s5 = sum(c for l, c in per_locate.items() if tickers.get(l) in five)
print(f"current 5-ticker allowlist book msgs: {s5} ({100 * s5 / book_total:.2f}% of all book msgs)")
