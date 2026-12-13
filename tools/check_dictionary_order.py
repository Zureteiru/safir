"""Compare every packed candidate, including ranks and POS, for pre-existing keys."""
from functools import lru_cache
from itertools import groupby
import struct
import sys
from pathlib import Path
import zlib


def items(path):
    data = Path(path).read_bytes()
    magic, version, _, compression, _, count, _, _, pages, anchors, _, _, _, blocks = struct.unpack_from("<4sIIHH9I", data)
    assert (magic, version, compression) == (b"VNPD", 2, 1)

    @lru_cache(maxsize=256)
    def block(i):
        offset, size, unpacked = struct.unpack_from("<IHH", data, blocks + i * 8)
        result = zlib.decompress(data[offset:offset + size], -15)
        assert len(result) == unpacked <= 16384
        return result

    for i in range(pages):
        page, size, length = struct.unpack_from("<IHH", data, anchors + i * 56 + 44)
        assert size <= 32768
        for j in range(length):
            key, b, p, gl, pos, _, rank = struct.unpack_from("<IHHHHHH", data, page + 8 + 16*j)
            start = page + 8 + 16*length + key
            end = data.index(0, start)
            record = block(b)
            a = record.index(0, p)
            r = record.index(0, a+1)
            assert record.index(0, r+1) == r+1+gl
            yield data[start:end], (record[p:a], record[a+1:r], pos, rank)
            count -= 1
    assert count == 0


def groups(path):
    for key, rows in groupby(items(path), lambda row: row[0]):
        yield key, [row[1] for row in rows]


if __name__ == "__main__":
    old = iter(groups(sys.argv[1]))
    current = next(old, None)
    matched = extra = records = 0
    for key, values in groups(sys.argv[2]):
        if current and key == current[0]:
            if values != current[1]:
                raise SystemExit(f"Changed lookup order, rank or grammar for {key!r}")
            matched += 1
            records += len(values)
            current = next(old, None)
        else:
            extra += 1
    if current:
        raise SystemExit(f"Missing key {current[0]!r}")
    print(f"PASS: {matched:,} keys, {records:,} ordered candidates unchanged, {extra:,} new keys")
