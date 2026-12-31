import tempfile
import unittest
from pathlib import Path

import trim_cache

OLD, NEW, SEEN, HEADERS, PASS, STALE_PASS = (c * 64 for c in "012345")
OBJECT, OTHER_OBJECT = "a" * 64, "b" * 64
RESULTS = {OLD: OTHER_OBJECT, NEW: OBJECT, SEEN: OBJECT, HEADERS: OBJECT, PASS: "", STALE_PASS: ""}
LOG = f"""
2026/12/30 23:02:51 GRPC AC GET {SEEN} OK
2026/12/30 23:02:52 GRPC AC GET {OLD} NOT FOUND
2026/12/30 23:02:53 GRPC AC PUT {NEW} OK
2026/12/30 23:02:54  PUT 200       127.0.0.1 /ac/{PASS}
2026/12/30 23:02:55 GRPC CAS GET {OTHER_OBJECT} OK
"""


class TrimCacheTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.cache = Path(directory.name)
        for name, names in RESULTS.items():
            self.write(f"ac.v2/{name[:2]}/{name}-1", b"\x12\x44" + names.encode())
        for name in (OBJECT, OTHER_OBJECT):
            self.write(f"cas.v2/{name[:2]}/{name}-2.v1", b"content")

    def write(self, name, data):
        path = self.cache / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def left(self):
        return {path.name[:64] for path in self.cache.glob("*/*/*")}

    def test_keeps_what_was_used_and_other_results_with_the_same_outputs(self):
        trim_cache.trim(self.cache, LOG)
        self.assertEqual(self.left(), {NEW, SEEN, HEADERS, PASS, OBJECT})

    def test_the_hash_changes_only_with_what_is_kept(self):
        first = trim_cache.trim(self.cache, LOG)
        self.write(f"ac.v2/{OLD[:2]}/{OLD}-9", OTHER_OBJECT.encode())
        self.assertEqual(trim_cache.trim(self.cache, LOG), first)
        self.write(f"ac.v2/66/{'6' * 64}-1", OBJECT.encode())
        self.assertNotEqual(trim_cache.trim(self.cache, LOG), first)

    def test_a_log_of_nothing_deletes_nothing(self):
        with self.assertRaises(SystemExit):
            trim_cache.trim(self.cache, "")
        self.assertEqual(len(self.left()), len(RESULTS) + 2)


if __name__ == "__main__":
    unittest.main()
