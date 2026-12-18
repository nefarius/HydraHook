"""Print one unverified AudioSesBuild initializer for a private validation build."""

import argparse
import hashlib
from pathlib import Path
import struct
import uuid

from layout import analyze_build, table_symbols
from survey import DLL, INPUT_ERRORS, PDB, version
from symbols import image, publics


def descriptor(pe, key, symbols, *, payload=False):
    fields, methods, render = analyze_build(pe, symbols)
    if fields.activity is None:
        raise ValueError("missing activity identity")
    tables = table_symbols(symbols)
    if any(len(values) != 1 for values in tables.values()) or tables["render"] != {render}:
        raise ValueError("missing or ambiguous vtable")
    addresses = [*methods, *(next(iter(tables[name])) for name in ("render", "inspectable", "client"))]
    size = pe.OPTIONAL_HEADER.SizeOfImage
    if len(set(addresses)) != 5 or any(not 0 < rva < size for rva in addresses):
        raise ValueError("invalid method or vtable RVA")
    for rva in addresses[2:]:
        section = pe.get_section_by_rva(rva)
        width = 40 if rva == render else 8
        if (rva % 8 or not section or section.IMAGE_SCN_MEM_WRITE or rva + width > size
                or not section.contains_rva(rva + width - 1)):
            raise ValueError("invalid vtable storage")

    # The mapped record must match the PDB identity read from the file.
    records = [d.struct for d in pe.DIRECTORY_ENTRY_DEBUG if d.struct.Type == 2]
    if len(records) != 1 or records[0].SizeOfData < 24:
        raise ValueError("missing or ambiguous mapped CodeView record")
    cv = records[0].AddressOfRawData
    expected = b"RSDS" + uuid.UUID(hex=key[:32]).bytes_le + struct.pack("<I", int(key[32:], 16))
    if not cv or cv + len(expected) > size or pe.get_data(cv, len(expected)) != expected:
        raise ValueError("mapped CodeView identity mismatch")

    offsets = (fields.parent, fields.format, fields.share_mode, fields.activity)
    if any(not 0 < offset <= 0xffffffff for offset in offsets):
        raise ValueError("invalid member offset")
    if payload:
        return struct.pack("<4sII24s9I", b"HHA1", size, cv, expected, *addresses, *offsets).hex()
    first = ", ".join(f"0x{x:02x}" for x in expected[:12])
    last = ", ".join(f"0x{x:02x}" for x in expected[12:])
    return (f"        {{{size:#x}, {cv:#x},\n"
            f"         {{{first},\n"
            f"          {last}}},\n"
            f"         {', '.join(map(hex, addresses))},\n"
            f"         {{{', '.join(map(hex, offsets))}}}}},")


def candidate(pair, *, payload=False):
    data = (pair / DLL).read_bytes()
    if hashlib.sha256(data).hexdigest() != pair.name:
        raise ValueError("cached DLL hash mismatch")
    pe, key = image(data)
    symbols = publics(pe, key, (pair / PDB).read_bytes())
    entry = descriptor(pe, key, symbols, payload=payload)
    if payload:
        return entry
    return f"        // Unverified {version(pe)} x64, DLL SHA-256 {pair.name}\n{entry}"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("pair", type=Path, help="directory named after the DLL SHA-256")
    parser.add_argument("--payload", action="store_true", help="emit unsigned HHA1 catalog payload as hex")
    args = parser.parse_args()
    try:
        print(candidate(args.pair, payload=args.payload))
    except INPUT_ERRORS as exc:
        parser.error(str(exc))
