#!/usr/bin/env python3
"""
tools/build_names.py - names.bin: people and place names for Safir (core/dict/safir_names.c).

  JMnedict (EDRDG, CC BY-SA 4.0), from yomidevs/jmdict-yomitan
  VNDB's character names (ODbL 1.0 / DbCL 1.0) for the games on the Switch, by title ID. Names VNDB
  marks as spoilers are left out. A game is found by its eShop number (VNDB links it, titledb has
  the title ID for it), or by its name when both sides agree on it.

Usage: python tools/build_names.py [out, default dist/names.bin]
Downloads go to .cache/ once; delete a file there for a newer one (VNDB makes a dump every day and
keeps no old ones, so only JMnedict is pinned).

File: "SN01", u32 number of games, then 65,537 u32 offsets of the buckets, the buckets, and the
games sorted by title ID: u64 title, u32 offset, u32 count. A bucket holds text rows, a row is
key TAB reading TAB gloss (';' between glosses). The bucket of a key is the FNV-1a hash of its first
character; when a start has too many names it is split: a row "\\1start" says that the names which
go on after it are in the bucket of one more character. The names of a game are in the bucket of
"title ID, TAB, name", and at the game's offset are the sorted hashes of its names alone.
"""
import collections
import hashlib
import json
import os
import re
import struct
import sys
import tarfile
import unicodedata
import urllib.request
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CACHE = os.path.join(ROOT, ".cache")
SOURCES = {
    "JMnedict.zip": ("https://github.com/yomidevs/jmdict-yomitan/releases/download/2026-12-24/JMnedict.zip",
                     "b89659f25d3859d25ed6aa9ad803cad1cdef8cefcf7342d783ac97291e022d5d"),
    "vndb-db.tar.zst": ("https://dl.vndb.org/dump/vndb-db-latest.tar.zst", None),
    "titledb-JP.ja.json": ("https://raw.githubusercontent.com/blawar/titledb/master/JP.ja.json", None),
}
BUCKETS = 65536
SPLIT = 1200        # bytes of names below one start before it is split
BUCKET_MAX = 4096   # the reader's buffer (SAFIR_NAMES_BUCKET)
GAME_MAX = 384      # names kept per game (SAFIR_NAMES_GAME)
KEY_MAX = 24        # characters

TYPES = {"surname": "surname", "fem": "female name", "masc": "male name", "given": "given name", "place": "place",
         "person": "person", "station": "station", "organization": "organization", "company": "company",
         "product": "product", "work": "work", "unclass": "name", "char": "character", "dei": "deity",
         "serv": "service", "group": "group", "ev": "event"}
ORDER = ["surname", "given name", "female name", "male name", "name", "place"]
ROLES = {"main": "protagonist", "primary": "main character", "side": "side character", "appears": "minor character"}


def fetch(name):
    path = os.path.join(CACHE, name)
    url, want = SOURCES[name]
    if not os.path.exists(path):
        os.makedirs(CACHE, exist_ok=True)
        print("downloading", url)
        urllib.request.urlretrieve(url, path + ".part")
        os.replace(path + ".part", path)
    if want:
        with open(path, "rb") as f:
            got = hashlib.sha256(f.read()).hexdigest()
        if got != want:
            sys.exit(f"{name}: SHA-256 {got}, expected {want}")
    return path


def fnv(data, h=2166136261):
    for b in data:
        h = ((h ^ b) * 16777619) & 0xFFFFFFFF
    return h


def clean(s):
    return re.sub(r"[\t\n;\x00-\x1f]+", " ", s).strip()


# ---- JMnedict ----

def jmnedict():
    """key -> list of (type, reading, gloss)"""
    out = collections.defaultdict(list)
    with zipfile.ZipFile(fetch("JMnedict.zip")) as z:
        for name in z.namelist():
            if not name.startswith("term_bank"):
                continue
            for term, reading, tags, _, _, gloss, *_ in json.loads(z.read(name)):
                term = unicodedata.normalize("NFC", term)
                if not term or len(term) > KEY_MAX or any(c in term for c in "\t\n"):
                    continue
                kinds = [TYPES.get(t, "name") for t in tags.split()] or ["name"]
                for kind in dict.fromkeys(kinds):
                    if reading:  # one reading, the gloss is English
                        out[term].append((kind, reading if reading != term else "", clean(", ".join(gloss))))
                    else:        # the glosses are the readings
                        out[term] += [(kind, r, "") for r in gloss]
    return out


def jm_row(key, entries):
    """One row per name: the reading goes in front when there is only one."""
    readings = list(dict.fromkeys(r for _, r, _ in entries if r))
    kinds = list(dict.fromkeys(k for k, _, _ in entries))
    kinds.sort(key=lambda k: ORDER.index(k) if k in ORDER else 9)
    one = readings[0] if len(readings) == 1 else ""
    gloss = []
    for kind in kinds:
        own = [e for e in entries if e[0] == kind]
        rs = list(dict.fromkeys(r for _, r, g in own if r and not g))[:8]
        en = list(dict.fromkeys((r if r and not one else "", g) for _, r, g in own if g))[:4]
        if rs and not one:
            gloss.append(kind + ": " + ", ".join(rs))
        elif not en:
            gloss.append(kind)
        gloss += [f"{kind}: {r + ' ' if r else ''}{g}" for r, g in en]
    return f"{key}\t{one}\t{';'.join(clean(g) for g in gloss)[:400]}"


# ---- romaji (VNDB writes long vowels as they are spelled) ----

KANA = {}
def _kana():
    rows = {"": "あいうえお", "k": "かきくけこ", "s": "さ し す せ そ".replace(" ", ""), "t": "たちつてと", "n": "なにぬねの",
            "h": "はひふへほ", "m": "まみむめも", "r": "らりるれろ", "g": "がぎぐげご", "z": "ざじずぜぞ",
            "d": "だぢづでど", "b": "ばびぶべぼ", "p": "ぱぴぷぺぽ"}
    for c, line in rows.items():
        for v, k in zip("aiueo", line):
            KANA[c + v] = k
    KANA.update({"shi": "し", "chi": "ち", "tsu": "つ", "fu": "ふ", "ji": "じ", "ya": "や", "yu": "ゆ", "yo": "よ",
                 "wa": "わ", "wo": "を", "vu": "ゔ"})
    for c, k in (("ky", "き"), ("sh", "し"), ("ch", "ち"), ("ny", "に"), ("hy", "ひ"), ("my", "み"), ("ry", "り"),
                 ("gy", "ぎ"), ("j", "じ"), ("jy", "じ"), ("by", "び"), ("py", "ぴ")):
        for v, s in (("a", "ゃ"), ("u", "ゅ"), ("o", "ょ")):
            KANA[c + v] = k + s
    KANA.update({"she": "しぇ", "che": "ちぇ", "je": "じぇ", "fa": "ふぁ", "fi": "ふぃ", "fe": "ふぇ", "fo": "ふぉ"})
_kana()


def to_kana(latin):
    s = unicodedata.normalize("NFD", latin.lower())
    s = s.replace("o\u0304", "ou").replace("u\u0304", "uu")
    out = ""
    i = 0
    while i < len(s):
        if s[i] in "' -":
            i += 1
            continue
        if i + 1 < len(s) and s[i] == s[i + 1] and s[i] in "kstpcgdbzj":
            out += "っ"
            i += 1
            continue
        if s[i:i + 3] == "tch":
            out += "っ"
            i += 1
            continue
        for n in (3, 2, 1):
            if s[i:i + n] in KANA:
                out += KANA[s[i:i + n]]
                i += n
                break
        else:
            if s[i] == "n" or (s[i] == "m" and s[i + 1:i + 2] in ("b", "p", "m")):
                out += "ん"
                i += 1
            else:
                return ""
    return out


def is_kanji(c):
    return "\u4e00" <= c <= "\u9fff" or "\u3400" <= c <= "\u4dbf" or c in "々ヶ〆"


def is_japanese(s):
    return any("\u3040" <= c <= "\u30ff" or is_kanji(c) for c in s)


# ---- VNDB ----

def table(tar, name):
    out = []
    for line in tar[name].decode("utf-8").split("\n"):
        if line:
            out.append([None if c == "\\N" else c.replace("\\n", " ").replace("\\t", " ").replace("\\\\", "\\")
                        for c in line.split("\t")])
    return out


def vndb_tables():
    from compression import zstd  # Python 3.14
    want = {"chars", "chars_names", "chars_alias", "chars_vns", "releases_vn", "releases_platforms", "releases_titles",
            "extlinks", "releases_extlinks", "vn_titles"}
    tar = {}
    with zstd.open(fetch("vndb-db.tar.zst"), "rb") as f, tarfile.open(fileobj=f, mode="r|") as t:
        for m in t:
            base = m.name.split("/")[-1]
            if m.name.startswith("db/") and (base in want or base.removesuffix(".header") in want):
                tar[base] = t.extractfile(m).read()
    return tar


NOISE = re.compile(r"(for)?(nintendo)?switch(2)?(版|edition)?|ダウンロード版|パッケージ版|通常版|限定版|初回限定.*|豪華版|特装版|"
                   r"完全生産限定版|デジタル.*版|スペシャルプライス|体験版")
def plain(title):
    s = unicodedata.normalize("NFKC", title).lower()
    s = "".join(c for c in s if c.isalnum() or c == "ー")
    return NOISE.sub("", s)


def games(tar):
    """title ID -> set of VNDB visual novels"""
    switch = {r for r, p in table(tar, "releases_platforms") if p == "swi"}
    vns = collections.defaultdict(set)
    for rid, vid, *_ in table(tar, "releases_vn"):
        if rid in switch:
            vns[rid].add(vid)
    site = {i: v for i, s, v in table(tar, "extlinks") if s == "nintendo_jp"}
    by_shop, by_name = {}, collections.defaultdict(set)
    for rid, link in table(tar, "releases_extlinks"):
        if rid in vns and link in site:
            by_shop.setdefault(site[link], set()).update(vns[rid])
    for rid, lang, _, title, _ in table(tar, "releases_titles"):
        if rid in vns and lang == "ja" and title and len(plain(title)) >= 2:
            by_name[plain(title)] |= vns[rid]
    on_switch = set().union(*vns.values())
    novels = collections.defaultdict(set)
    for vid, lang, _, title, _ in table(tar, "vn_titles"):
        if vid in on_switch and lang == "ja" and title and len(plain(title)) >= 2:
            novels[plain(title)].add(vid)
    out, how = {}, collections.Counter()
    with open(fetch("titledb-JP.ja.json"), encoding="utf-8") as f:
        db = json.load(f)
    for nsu, t in db.items():
        tid = t.get("id")
        if not tid or len(tid) != 16 or not tid.endswith("000"):
            continue  # an add-on
        found = by_shop.get(str(nsu)) or by_shop.get(str(t.get("nsuId")))
        kind = "eShop number"
        if not found and t.get("name"):
            found, kind = by_name.get(plain(t["name"])) or novels.get(plain(t["name"])), "name"
        if found:
            out.setdefault(int(tid, 16), set()).update(found)
            how[kind] += 1
    print(f"games: {len(out):,} titles ({dict(how)})")
    return out


def characters(tar):
    """VN -> list of (role order, role, id)"""
    order = list(ROLES)
    vn = collections.defaultdict(dict)
    for cid, vid, _, role, spoil in table(tar, "chars_vns"):
        if spoil == "0":
            old = vn[vid].get(cid)
            if old is None or order.index(role) < order.index(old):
                vn[vid][cid] = role
    names = collections.defaultdict(list)
    for cid, lang, name, latin in table(tar, "chars_names"):
        if lang == "ja":
            names[cid].append((name, latin, False))
    for cid, spoil, name, latin in table(tar, "chars_alias"):
        if spoil == "0" and is_japanese(name):
            names[cid].append((name, latin, True))
    return vn, names


def game_rows(vids, vn, names):
    """key -> (reading, gloss)"""
    cast = {}
    for v in vids:
        for cid, role in vn.get(v, {}).items():
            if cid not in cast or list(ROLES).index(role) < list(ROLES).index(cast[cid]):
                cast[cid] = role
    rows = {}
    def put(key, reading, gloss):
        key = unicodedata.normalize("NFC", clean(key).replace(" ", ""))
        if not 1 <= len(key) <= KEY_MAX or not is_japanese(key) or (len(key) == 1 and not is_kanji(key)):
            return
        old = rows.get(key)
        if old is None:
            rows[key] = [reading, [gloss]]
        else:
            if old[0] != reading:
                old[0] = ""
            if gloss not in old[1] and len(old[1]) < 4:
                old[1].append(gloss)
    for cid, role in sorted(cast.items(), key=lambda c: (list(ROLES).index(c[1]), int(c[0][1:]))):
        main = names[cid][0] if names[cid] else None
        for name, latin, alias in names[cid]:
            name = re.sub(r"\s+", " ", name).strip()
            latin = clean(latin or "")
            who = clean((main[1] if main else "") or latin or name)
            kana = to_kana(latin) if any(is_kanji(c) for c in name) else ""
            what = f"{latin or name} ({ROLES[role]})" if not alias else f"{latin or name}: other name of {who}"
            put(name, kana, what)
            a, b = name.split(" "), latin.split(" ")
            if len(a) == 2:  # surname and given name
                for k in (0, 1):
                    part = b[k] if len(b) == 2 else ""
                    put(a[k], to_kana(part) if any(is_kanji(c) for c in a[k]) else "",
                        f"{who} ({ROLES[role]})")
            elif len(a) == 1 and re.fullmatch(r"[\u30a0-\u30ff＝=]+", name):
                parts = re.split(r"[・＝=]", name)
                if len(parts) > 1:
                    for k, p in enumerate(parts):
                        if len(p) >= 2:
                            put(p, "", f"{who} ({ROLES[role]})")
        if len(rows) >= GAME_MAX - 8:
            break
    return dict(list(rows.items())[:GAME_MAX])


# ---- the file ----

def build(out_path):
    buckets = collections.defaultdict(list)
    def add(start, row):
        buckets[fnv(start.encode()) >> 16].append(row)

    names = jmnedict()
    rows = {k: jm_row(k, v) for k, v in names.items()}
    below = collections.Counter()
    for k, row in rows.items():
        for n in range(1, len(k) + 1):
            below[k[:n]] += len(row.encode()) + 1
    def split(start):  # names that go on after this start are one level deeper
        return below[start] > SPLIT
    marks = set()
    for k, row in rows.items():
        n = 1
        while n < len(k) and split(k[:n]):
            marks.add(k[:n])
            n += 1
        add(k[:n], row)
    for m in sorted(marks):
        add(m, "\1" + m)
    print(f"JMnedict: {len(rows):,} names, {len(marks):,} split starts")

    tar = vndb_tables()
    cast, char_names = characters(tar)
    table_rows = []
    total = 0
    blob = bytearray()
    for tid, vids in sorted(games(tar).items()):
        g = game_rows(vids, cast, char_names)
        if not g:
            continue
        table_rows.append((tid, len(blob), len(g)))
        for h in sorted(fnv(key.encode()) for key in g):
            blob += struct.pack("<I", h)
        for key, (reading, gloss) in g.items():
            add(f"{tid:016X}\t{key}", f"{tid:016X}\t{key}\t{reading}\t{';'.join(clean(x) for x in gloss)[:400]}")
        total += len(g)
    print(f"VNDB: {total:,} names of characters in {len(table_rows):,} games")

    head = 8 + 4 * (BUCKETS + 1)
    offsets, body, biggest = [], bytearray(), 0
    for b in range(BUCKETS):
        offsets.append(head + len(body))
        data = "".join(r + "\n" for r in buckets.get(b, ())).encode()
        biggest = max(biggest, len(data))
        body += data
    offsets.append(head + len(body))
    if biggest > BUCKET_MAX:
        sys.exit(f"a bucket has {biggest} bytes, the reader takes {BUCKET_MAX}")
    games_at = head + len(body)
    pad = -games_at % 8
    hashes_at = games_at + pad + 16 * len(table_rows)
    tmp = out_path + ".tmp"
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    with open(tmp, "wb") as f:
        f.write(b"SN01" + struct.pack("<I", len(table_rows)))
        f.write(struct.pack(f"<{BUCKETS + 1}I", *offsets))
        f.write(body + b"\0" * pad)
        for tid, off, n in table_rows:
            f.write(struct.pack("<QII", tid, hashes_at + off, n))
        f.write(blob)
    os.replace(tmp, out_path)
    print(f"{out_path}: {os.path.getsize(out_path):,} B, largest bucket {biggest} B")
    return [t for t, _, _ in table_rows]


if __name__ == "__main__":
    build(sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "dist", "names.bin"))
