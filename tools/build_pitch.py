"""Merge Yomitan pitch banks, Kanjium and UniDic for offline Jitendex lookup."""
from collections import defaultdict
import argparse
import csv
import io
import json
import zipfile
import hashlib
from pathlib import Path
import re
import struct
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]
REV = "9ebca4589565c696e7c39e089e2e928ad65f678c"
URL = f"https://raw.githubusercontent.com/mifunetoshiro/kanjium/{REV}/data/source_files/raw/accents.txt"
SHA = "8bd0dd127dab32ceec94cb03ab1ba6b68858ea73421dfa1731af2f373deb4f20"


UNI = "unidic-cwj-3.1.0"
UNI_SHA = "340651aa78cc02caf690f94de8809d41c4acda694226517884ecad81c51523fc"


def add(entries, word, reading, values):
    if not word or any(c in word + reading for c in "\0\r\n\t"):
        raise ValueError("invalid pitch key")
    key = (word, reading or word)
    for number in values:
        if not ((type(number) is int and 0 <= number <= 85) or
                (isinstance(number, str) and re.fullmatch("[HL]+", number))):
            raise ValueError(f"Invalid downstep for {word}: {number}")
        if number not in entries[key]:
            entries[key].append(number)


def import_yomitan(entries, path):
    count = 0
    with zipfile.ZipFile(path) as z:
        for name in sorted(z.namelist()):
            if not re.fullmatch(r"term_meta_bank_\d+\.json", name):
                continue
            for word, kind, value in json.loads(z.read(name)):
                if kind != "pitch":
                    continue
                reading = value.get("reading") or word
                for accent in value["pitches"]:
                    p = accent["position"]
                    if isinstance(p, str) and p.isdecimal():
                        p = int(p)
                    add(entries, word, reading, [p])
                    count += 1
    if not count:
        raise ValueError(f"No pitch metadata in {path}")
    print(f"{path.name}: {count:,} pitch records")


def hiragana(kana):
    return "".join(chr(ord(c) - 96) if "ァ" <= c <= "ヶ" else c for c in kana)


def unidic(entries, keys):
    path = ROOT / ".cache" / (UNI + ".zip")
    def verified(file):
        if not file.exists():
            return False
        h = hashlib.sha256()
        with file.open("rb") as f:
            for block in iter(lambda: f.read(1 << 20), b""):
                h.update(block)
        return h.hexdigest() == UNI_SHA

    if not verified(path):
        from urllib.request import urlretrieve
        tmp = path.with_suffix(".part")
        urlretrieve("https://clrd.ninjal.ac.jp/unidic_archive/cwj/3.1.0/" + path.name, tmp)
        if not verified(tmp):
            raise ValueError("UniDic checksum mismatch: " + str(tmp))
        tmp.replace(path)
    targets = defaultdict(list)
    for w, r in keys:
        targets[w, hiragana(r)].append(r)
    with zipfile.ZipFile(path) as z:
        (ROOT / "dist/unidic-license.txt").write_bytes(z.read(UNI + "/liceses/BSD"))
        with z.open(UNI + "/lex_3_1.csv") as f:
            for row in csv.reader(io.TextIOWrapper(f, encoding="utf8")):
                # orthBase, kanaBase, aType. Exclude proper names and inflected surfaces.
                if row[0] != row[14] or row[5] == "固有名詞" or not re.fullmatch(r"\d+(,\d+)*", row[28]):
                    continue
                for r in targets.get((row[14], hiragana(row[25])), ()):
                    add(entries, row[14], r, map(int, row[28].split(",")))


def build(data, banks, rows):
    entries = defaultdict(list)
    for path in banks:
        import_yomitan(entries, path)
    for line in data.decode("utf8").splitlines():
        word, reading, accents = line.split("\t")
        add(entries, word, reading, map(int, re.findall(r"\d+", accents)))
    keys = {(w, r) for seq, w, r, rank in rows}
    print(f"Before UniDic: {len(keys.intersection(entries)):,} matches")
    unidic(entries, keys)
    # Only transfer between spellings of the same dictionary entry and reading.
    # Never infer a pattern from a different word that happens to sound the same.
    groups = defaultdict(set)
    for seq, w, r, rank in rows:
        if (w, r) in entries:
            groups[seq, r].add(tuple(entries[w, r]))
    candidates = defaultdict(set)
    for seq, w, r, rank in rows:
        if (w, r) not in entries:
            candidates[w, r].update(groups.get((seq, r), ()))
    for (w, r), choices in candidates.items():
        if len(choices) == 1:
            add(entries, w, r, next(iter(choices)))
    common = {(w, r) for seq, w, r, rank in rows if 0 < int(rank) <= 10000}
    for label, scope in [("Jitendex", keys), ("Jiten rank <= 10000", common)]:
        print(f"{label}: {len(scope.intersection(entries)):,}/{len(scope):,} matched")
    buckets = [bytearray() for _ in range(65536)]
    for (word, reading), values in sorted(entries.items()):
        key = f"{word}\t{reading}".encode()
        value = ",".join(map(str, values)).encode()
        if len(key) >= 160 or len(value) >= 64:
            raise ValueError(f"Pitch record too long: {word}")
        h = 2166136261
        for c in key:
            h = ((h ^ c) * 16777619) & 0xffffffff
        buckets[h >> 16].extend(key + b"\t" + value + b"\n")
    if max(map(len, buckets)) > 1024:
        raise ValueError("Pitch bucket exceeds reader buffer")
    offsets = [4 + 4 * (len(buckets) + 1)]
    for bucket in buckets:
        offsets.append(offsets[-1] + len(bucket))
    return b"SP02" + struct.pack("<65537I", *offsets) + b"".join(buckets)


if __name__ == "__main__":
    cache = ROOT / ".cache/accents.txt"
    data = cache.read_bytes() if cache.exists() else urlopen(URL, timeout=45).read()
    if hashlib.sha256(data).hexdigest() != SHA:
        raise SystemExit("Kanjium source checksum mismatch")
    cache.parent.mkdir(exist_ok=True)
    if not cache.exists():
        cache.write_bytes(data)
    (ROOT / "dist").mkdir(exist_ok=True)
    parser = argparse.ArgumentParser()
    parser.add_argument("banks", type=Path, nargs="*", help="Yomitan pitch ZIPs, highest priority first")
    args = parser.parse_args()
    keys = (ROOT / "dist/pitch-keys.tsv").read_text(encoding="utf8").splitlines()
    banks = args.banks or sorted((ROOT / ".cache/pitch").glob("*.zip"))
    output = build(data, banks, [row.split("\t") for row in keys])
    (ROOT / "dist/pitch-sources.json").write_text(json.dumps([p.name for p in banks]), encoding="utf8")
    (ROOT / "dist/pitch.bin").write_bytes(output)
