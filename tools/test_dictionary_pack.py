"""Run with python tools/test_dictionary_pack.py from the Safir checkout."""
import json
import tempfile
import unittest
import zipfile
from collections import defaultdict
from pathlib import Path

from build_pitch import import_yomitan
from dict_packer import TermEntry, jitendex_senses, preserve_lookup


class DictionaryPack(unittest.TestCase):
    def test_nested_senses(self):
        def node(kind, value):
            return {"data": {"content": kind}, "content": value}
        pos = node("part-of-speech-info", "noun")
        pos["data"]["code"] = "n"
        root = node("sense-group", [
            pos, node("sense", [node("glossary", "river"), node("example-sentence", "omit")]),
            node("sense", node("extra-info", node("info-gloss", node("info-gloss-content", "stream")))),
            node("attribution", "omit")])
        self.assertEqual(jitendex_senses(root), (["river", "stream"], "n"))

    def test_order(self):
        first = TermEntry("は", "は", "topic", freq_rank=2)
        first.sequence = 42
        other = TermEntry("は", "は", "interjection")
        fresh = TermEntry("は", "は", "indicates topic")
        fresh.sequence = 42
        new = TermEntry("葉", "は", "leaf")
        new.aliases = ["は"]
        result = preserve_lookup([first], [other, new, fresh])
        self.assertEqual(result, [first, new])
        self.assertEqual((first.glossary, first.freq_rank), ("indicates topic", 2))
        self.assertFalse(new.index_reading)
        self.assertEqual(new.aliases, [])

    def test_multiple_pitch_banks(self):
        entries = defaultdict(list)
        with tempfile.TemporaryDirectory() as folder:
            for i, values in enumerate(([3, 2], [2, "LHL"])):
                path = Path(folder) / f"pitch-{i}.zip"
                bank = [["頭", "pitch", {"reading":"あたま", "pitches":[{"position":p} for p in values]}]]
                with zipfile.ZipFile(path, "w") as z:
                    z.writestr("term_meta_bank_1.json", json.dumps(bank))
                import_yomitan(entries, path)
        self.assertEqual(entries["頭", "あたま"], [3, 2, "LHL"])
        self.assertNotIn(("頭", "かしら"), entries)


if __name__ == "__main__":
    unittest.main()
