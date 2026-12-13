"""Build a bounded, exact headword/reading index from Kanjium."""
from collections import defaultdict
import hashlib
from pathlib import Path
import re
import struct
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]
REV = "9ebca4589565c696e7c39e089e2e928ad65f678c"
URL = f"https://raw.githubusercontent.com/mifunetoshiro/kanjium/{REV}/data/source_files/raw/accents.txt"
SHA = "8bd0dd127dab32ceec94cb03ab1ba6b68858ea73421dfa1731af2f373deb4f20"


def build(data):
    entries = defaultdict(list)
    for line in data.decode("utf8").splitlines():
        word, reading, accents = line.split("\t")
        values = entries[f"{word}\t{reading or word}".encode()]
        for number in re.findall(r"\d+", accents):
            if number not in values:
                values.append(number)
    buckets = [bytearray() for _ in range(16384)]
    for key, values in entries.items():
        h = 2166136261
        for c in key:
            h = ((h ^ c) * 16777619) & 0xffffffff
        buckets[h >> 18].extend(key + b"\t" + ",".join(values).encode() + b"\n")
    assert max(map(len, buckets)) <= 1024
    offsets = [4 + 4 * (len(buckets) + 1)]
    for bucket in buckets:
        offsets.append(offsets[-1] + len(bucket))
    return b"SP01" + struct.pack("<16385I", *offsets) + b"".join(buckets)


if __name__ == "__main__":
    cache = ROOT / ".cache/accents.txt"
    data = cache.read_bytes() if cache.exists() else urlopen(URL, timeout=45).read()
    if hashlib.sha256(data).hexdigest() != SHA:
        raise SystemExit("Kanjium source checksum mismatch")
    cache.parent.mkdir(exist_ok=True)
    if not cache.exists():
        cache.write_bytes(data)
    (ROOT / "dist").mkdir(exist_ok=True)
    (ROOT / "dist/pitch.bin").write_bytes(build(data))
