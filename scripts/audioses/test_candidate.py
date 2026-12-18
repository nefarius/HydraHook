"""Generate descriptors from synthetic evidence without downloading binaries."""

from types import SimpleNamespace
import struct
import unittest
from unittest.mock import patch

from candidate import descriptor
from layout import Layout


class CandidateTests(unittest.TestCase):
    def setUp(self):
        self.cv = b"RSDS" + bytes(16) + b"\x01\0\0\0"
        record = SimpleNamespace(Type=2, SizeOfData=40, AddressOfRawData=256)
        section = SimpleNamespace(IMAGE_SCN_MEM_WRITE=False, contains_rva=lambda rva: rva < 2048)
        self.pe = SimpleNamespace(OPTIONAL_HEADER=SimpleNamespace(SizeOfImage=4096),
                                  DIRECTORY_ENTRY_DEBUG=[SimpleNamespace(struct=record)],
                                  get_data=lambda rva, size: self.cv[:size],
                                  get_section_by_rva=lambda rva: section)
        self.tables = {"render": {512}, "inspectable": {768}, "client": {896}}
        self.layout = Layout(16, 24, 48, 64)

    def generate(self, payload=False):
        with (patch("candidate.analyze_build", return_value=(self.layout, [64, 128], 512)),
                patch("candidate.table_symbols", return_value=self.tables)):
            return descriptor(self.pe, "0" * 32 + "1", {}, payload=payload)

    def test_catalog_wire_format(self):
        data = bytes.fromhex(self.generate(payload=True))
        self.assertEqual(struct.unpack("<4sII24s9I", data),
                         (b"HHA1", 4096, 256, self.cv, 64, 128, 512, 768, 896, 16, 24, 48, 64))

    def test_build_identity_and_field_order(self):
        entry = self.generate()
        self.assertIn("{0x1000, 0x100,", entry)
        self.assertIn("0x40, 0x80, 0x200, 0x300, 0x380,", entry)
        self.assertIn("{0x10, 0x18, 0x30, 0x40}", entry)

    def test_reject_incomplete_or_conflicting_tables(self):
        for bad in (set(), {896, 904}, {512}, {4096}, {2048}):
            self.tables["client"] = bad
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                self.generate()

    def test_reject_changed_mapped_identity(self):
        self.cv = self.cv[:-1] + b"\x02"
        with self.assertRaisesRegex(ValueError, "identity mismatch"):
            self.generate()

    def test_reject_partial_layout(self):
        self.layout = Layout(16, 24, 48, None)
        with self.assertRaisesRegex(ValueError, "activity"):
            self.generate()
