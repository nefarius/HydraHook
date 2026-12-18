"""Offline tests using synthetic records. No Windows installation or downloads."""

import gzip
import hashlib
import json
from pathlib import Path
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from iced_x86 import Decoder

import fetch
from layout import Layout, analyze, combine, evidence
from survey import DLL, INDEX, load_index, summarize, survey
from symbols import method, publics


def observations(code):
    return evidence(list(Decoder(64, bytes.fromhex(code))), {0x1000})


# Synthetic unrelated member positions. Both copies of the packet method
# must independently provide evidence for the same three or four fields.
FORMAT = "48 8b 41 18 0f b7 50 0c 0f af d3"  # word load, then multiply by frames
MODE = "48 8b 41 10 83 78 30 01"             # parent->mode compared to 1
ACTIVITY = "0f 10 40 40 ff 15 e3 0f 00 00"  # 16-byte load before imported call


class LayoutTests(unittest.TestCase):
    def test_complete_and_partial(self):
        full = observations(FORMAT + MODE + ACTIVITY)
        self.assertEqual(combine(full, full), Layout(16, 24, 48, 64))
        partial = observations(FORMAT + MODE)
        self.assertEqual(combine(partial, partial), Layout(16, 24, 48, None))
        with self.assertRaisesRegex(ValueError, "activity disagreement"):
            combine(full, partial)

    def test_reject_conflicts_and_missing_evidence(self):
        normal = observations(FORMAT + MODE)
        other = FORMAT.replace("41 18", "41 20")
        for code in (other + MODE, FORMAT + other + MODE, FORMAT + MODE[:-2] + "02",
                     FORMAT.replace("0f af d3", "31 d2 0f af d3") + MODE):
            with self.subTest(code=code), self.assertRaises(ValueError):
                obs = observations(code)
                combine(obs, normal)

    def test_lost_aliases(self):
        # A call clobbers RCX. A conditional assignment loses it at the join.
        for prefix in ("e8 00 00 00 00", "75 02 31 c9"):
            with self.subTest(prefix=prefix):
                self.assertFalse(observations(prefix + FORMAT)[0])
        copy = "48 8b d9 e8 00 00 00 00"  # save 'this' in nonvolatile RBX
        self.assertEqual(observations(copy + FORMAT.replace("41 18", "43 18"))[0], {24})

    def test_duplicate_or_wrong_vtable(self):
        names = {b"?GetBuffer@CAudioRenderClient@@": {10}, b"?ReleaseBuffer@CAudioRenderClient@@": {20},
                 b"??_7CAudioRenderClient@@6BIAudioRenderClient@@@": {999}}
        pair = struct.pack("<QQ", 10, 20)
        pe = SimpleNamespace(OPTIONAL_HEADER=SimpleNamespace(ImageBase=0))
        for data in (pair, pair * 2, b""):
            pe.sections = [SimpleNamespace(Name=b".rdata", VirtualAddress=128, IMAGE_SCN_MEM_WRITE=False,
                                           get_data=lambda: bytes(24) + data)]
            with self.subTest(data=data), self.assertRaisesRegex(ValueError, "render"):
                analyze(pe, names)


def pdb_fixture():
    # One page per stream, including a public record with nonzero trailing padding.
    data = bytearray(512 * 6)
    data[:32] = b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\0\0\0"
    struct.pack_into("<6I", data, 32, 512, 0, 6, 36, 0, 1)
    struct.pack_into("<I", data, 512, 2)
    struct.pack_into("<9I", data, 1024, 5, 0, 28, 0, 64, 20, 3, 4, 5)
    struct.pack_into("<I", data, 2048 + 8, 1)
    struct.pack_into("<H", data, 2048 + 20, 4)
    struct.pack_into("<HHIIH6s", data, 2560, 18, 0x110E, 0, 32, 1, b"test\0x")
    return bytes(data)


class SymbolTests(unittest.TestCase):
    def test_guid_age_and_section(self):
        pe = SimpleNamespace(sections=[SimpleNamespace(VirtualAddress=0x1000)])
        data = pdb_fixture()
        key = "0" * 32 + "1"
        self.assertEqual(publics(pe, key, data), {b"test": {0x1020}})
        for other in ("1" + key[1:], key[:-1] + "2"):
            with self.assertRaisesRegex(ValueError, "GUID/age"):
                publics(pe, other, data)
        with self.assertRaises(ValueError):
            publics(pe, key, data[:-1])

    def test_chained_function_boundary(self):
        pe = SimpleNamespace()
        pe.get_section_by_rva = lambda _: SimpleNamespace(IMAGE_SCN_MEM_EXECUTE=True, contains_rva=lambda r: r < 100)
        table = SimpleNamespace(VirtualAddress=100, Size=36)
        pe.OPTIONAL_HEADER = SimpleNamespace(DATA_DIRECTORY={3: table})
        data = bytearray(200)
        struct.pack_into("<9I", data, 100, 10, 20, 50, 20, 30, 60, 30, 40, 80)
        struct.pack_into("<4B4x3I", data, 60, 0x21, 0, 1, 0, 10, 20, 50)
        pe.get_data = lambda start, size: data[start:start + size]
        self.assertEqual(len(method(pe, 10)), 20)


class CoverageTests(unittest.TestCase):
    def test_non_string_version_is_treated_as_missing(self):
        info = {"machineType": 0x8664, "timestamp": 10, "virtualSize": 100}
        records = {letter * 64: {"fileInfo": dict(info, version=value)}
                   for letter, value in (("a", None), ("b", 123), ("c", "10.0.1.2 (build)"))}
        with tempfile.TemporaryDirectory() as root:
            cache = Path(root)
            snapshot = gzip.compress(json.dumps(records).encode())
            with patch.object(fetch, "download", return_value=snapshot):
                _, keys = fetch.collection_index(cache / INDEX)
            self.assertEqual(keys, ["0000000A64"])
            self.assertEqual((cache / INDEX).read_bytes(), snapshot)
            rows = survey(cache, False)["rows"]
            self.assertEqual([row["index_version"] for row in rows], ["", "", "10.0.1.2"])

    def test_failed_collector_adopts_already_published_index(self):
        info = {"machineType": 0x8664, "timestamp": 10, "virtualSize": 100}
        published = gzip.compress(json.dumps({"a" * 64: {"fileInfo": info}}).encode())
        missing_timestamp = {"b" * 64: {"fileInfo": {"machineType": 0x8664, "virtualSize": 100}}}
        for response in (None, {}, [], {"b" * 64: None}, missing_timestamp):
            with self.subTest(response=response), tempfile.TemporaryDirectory() as root:
                path = Path(root) / INDEX

                def download(url):
                    path.write_bytes(published)
                    if response is None:
                        raise TimeoutError
                    return gzip.compress(json.dumps(response).encode())

                with patch.object(fetch, "download", side_effect=download):
                    _, keys = fetch.collection_index(path)
                self.assertEqual(keys, ["0000000A64"])
                self.assertEqual(path.read_bytes(), published)

    def test_index_size_limits_before_json_parsing(self):
        record = {"fileInfo": {"machineType": 0x8664, "timestamp": 10, "virtualSize": 100}}
        limit = 512
        valid = gzip.compress(json.dumps({"a" * 64: record}).encode().ljust(limit))
        with tempfile.TemporaryDirectory() as root, patch("survey.MAX_INDEX_BYTES", limit):
            cache = Path(root)
            path = cache / INDEX
            # A second gzip member must count toward the same expanded budget.
            for form, data in (("expanded", valid + gzip.compress(b" ")),
                               ("compressed", valid.ljust(limit + 1, b"\0"))):
                with self.subTest(form=form), patch("survey.json.loads") as parse:
                    with patch.object(fetch, "download", return_value=data):
                        with self.assertRaisesRegex(ValueError, f"{form} index exceeds"):
                            fetch.collection_index(path)
                    self.assertFalse(path.exists())
                    path.write_bytes(data)
                    with self.assertRaisesRegex(ValueError, f"{form} index exceeds"):
                        survey(cache, False)
                    parse.assert_not_called()
                    path.unlink()
            path.write_bytes(valid.ljust(limit, b"\0"))
            self.assertEqual(survey(cache, False)["indexed"], 1)

    def test_collector_adopts_index_published_during_download(self):
        def snapshot(timestamp):
            info = {"machineType": 0x8664, "timestamp": timestamp, "virtualSize": 100}
            return gzip.compress(json.dumps({"a" * 64: {"fileInfo": info}}).encode())

        with tempfile.TemporaryDirectory() as root:
            cache = Path(root)
            published = snapshot(10)

            def download(url):
                # Another collector publishes its snapshot before our download finishes.
                (cache / INDEX).write_bytes(published)
                return snapshot(11)

            with (patch("sys.argv", ["fetch.py", root]),
                  patch.object(fetch, "download", side_effect=download),
                  patch.object(fetch, "collect", return_value=True) as collect):
                self.assertEqual(fetch.main(), 0)
                self.assertEqual((cache / INDEX).read_bytes(), published)
                collect.assert_called_once_with(cache, "0000000A64", None)

    def test_bad_first_download_does_not_prevent_retry(self):
        record = {"fileInfo": {"machineType": 0x8664, "timestamp": 10, "virtualSize": 100}}
        no_keys = gzip.compress(json.dumps({"a" * 64: {"fileInfo": {"machineType": 0x8664}}}).encode())
        valid = gzip.compress(json.dumps({"a" * 64: record}).encode())
        responses = [gzip.compress(b"{}"), no_keys, valid]
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / INDEX
            with (patch("sys.argv", ["fetch.py", root]),
                  patch.object(fetch, "download", side_effect=responses) as download,
                  patch.object(fetch, "collect", return_value=True) as collect):
                for error in ("no x64", "no downloadable x64"):
                    with self.assertRaisesRegex(ValueError, error):
                        fetch.main()
                    self.assertFalse(path.exists())
                    collect.assert_not_called()
                self.assertEqual(fetch.main(), 0)
                self.assertEqual(path.read_bytes(), valid)
                self.assertEqual(fetch.main(), 0)
                self.assertEqual(download.call_count, len(responses))

    def test_digest_follows_parsed_snapshot_when_collector_replaces_index(self):
        record = {"fileInfo": {"machineType": 0x8664, "timestamp": 10, "virtualSize": 100}}
        original = gzip.compress(json.dumps({"a" * 64: record}).encode())
        replacement = gzip.compress(json.dumps({"b" * 64: record}).encode())
        with tempfile.TemporaryDirectory() as root:
            cache = Path(root)
            (cache / INDEX).write_bytes(original)

            def replace_after_parsing(source):
                index = load_index(source)
                fetch.store(cache / INDEX, replacement)
                return index

            with patch("survey.load_index", side_effect=replace_after_parsing):
                report = survey(cache, False)
            self.assertEqual((cache / INDEX).read_bytes(), replacement)
            self.assertEqual([r["sha256"] for r in report["rows"]], ["a" * 64])
            self.assertEqual(report["index_sha256"], hashlib.sha256(original).hexdigest())

    def test_group_by_fields_independently_of_build_and_symbols(self):
        first = dict(fields={"share_mode": 24, "activity": 32}, version="10.0.19041.1",
                     source="indexed", named_tables=[])
        other = dict(first, version="10.0.22000.1", source="alternate", named_tables=["a", "b", "c"])
        partial = dict(first, fields={"share_mode": 24, "activity": None})
        groups = summarize([first, other, partial, {"status": "unresolved"}])
        self.assertEqual(len(groups), 2)
        self.assertEqual(groups[0]["builds"], {"19041": 1, "22000": 1})
        self.assertEqual(groups[0]["indexed"], 1)
        self.assertEqual(groups[0]["all_table_names"], 1)

    def test_missing_hashes_and_alternates_stay_separate(self):
        with tempfile.TemporaryDirectory() as root:
            cache = Path(root)
            record = {"fileInfo": {"machineType": 0x8664, "timestamp": 10, "virtualSize": 100}}
            with gzip.open(cache / INDEX, "wt") as f:
                json.dump({"a" * 64: record, "b" * 64: record,
                           "c" * 64: {"fileInfo": {"machineType": 332}}}, f)
            for letter in ("a", "d"):
                folder = cache / (letter * 64)
                folder.mkdir()
                (folder / DLL).write_bytes(b"wrong hash")
            with patch.object(fetch, "download", side_effect=AssertionError):
                self.assertEqual(len(survey(cache, False)["rows"]), 2)
                report = survey(cache, True)
            self.assertEqual(report["indexed"], 2)
            self.assertFalse(report["groups"])
            self.assertEqual([r["source"] for r in report["rows"]], ["indexed", "indexed", "alternate"])
            self.assertEqual([r["reason"] for r in report["rows"]],
                             ["cached DLL hash mismatch", "missing exact DLL", "cached DLL hash mismatch"])


if __name__ == "__main__":
    unittest.main()
