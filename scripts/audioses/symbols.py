"""Read only the AudioSes PE and MSF 7.0 public symbol records needed by the survey."""

import struct
import uuid

import pefile


def image(data):
    pe = pefile.PE(data=data, fast_load=True)
    if pe.FILE_HEADER.Machine != 0x8664 or pe.OPTIONAL_HEADER.Magic != 0x20B:
        raise ValueError("expected an x64 PE")
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_DEBUG"]])
    records = [d.entry for d in getattr(pe, "DIRECTORY_ENTRY_DEBUG", [])
               if d.struct.Type == 2 and getattr(d.entry, "CvSignature", None) == b"RSDS"]
    if len(records) != 1 or records[0].PdbFileName.rstrip(b"\0").lower() != b"audioses.pdb":
        raise ValueError("missing or ambiguous AudioSes CodeView record")
    return pe, records[0].Signature_String


def _streams(data):
    """MSF stream directory. Read blocks lazily and bound all page lists to the file."""
    if not data.startswith(b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\0\0\0"):
        raise ValueError("expected an MSF 7 PDB")
    block, _, count, size, _, page = struct.unpack_from("<6I", data, 32)
    if block not in (512, 1024, 2048, 4096) or count * block != len(data):
        raise ValueError("invalid MSF geometry")

    def read(source, start, length):
        n = (length + block - 1) // block
        if n > count or start + n * 4 > len(source):
            raise ValueError("invalid MSF block list")
        pages = struct.unpack_from(f"<{n}I", source, start)
        if any(p >= count for p in pages):
            raise ValueError("invalid MSF block")
        return b"".join(data[p * block:(p + 1) * block] for p in pages)[:length]

    directory = read(data, page * block, size)
    total, = struct.unpack_from("<I", directory)
    if total > 65536 or total < 4:
        raise ValueError("invalid PDB stream count")
    pos = 4 + 4 * total
    entries = []
    for length in struct.unpack_from(f"<{total}I", directory, 4):
        length = 0 if length == 0xFFFFFFFF else length
        entries.append((pos, length))
        pos += 4 * ((length + block - 1) // block)
    if pos > len(directory):
        raise ValueError("truncated stream directory")

    def stream(i):
        if i >= total:
            raise ValueError("missing PDB stream")
        return read(directory, *entries[i])

    return stream


def publics(pe, key, data):
    stream = _streams(data)
    info, dbi = stream(1), stream(3)
    guid = uuid.UUID(bytes_le=info[12:28]).hex.upper()
    age, = struct.unpack_from("<I", dbi, 8)
    if f"{guid}{age:X}" != key:
        raise ValueError("PDB GUID/age mismatch")
    index, = struct.unpack_from("<H", dbi, 20)
    records = stream(index)
    pos = 0
    result = {}
    while pos < len(records):
        length, kind = struct.unpack_from("<HH", records, pos)
        end = pos + 2 + length
        if length < 2 or end > len(records):
            raise ValueError("invalid CodeView symbol length")
        if kind == 0x110E:  # S_PUB32
            if length < 13 or records.find(b"\0", pos + 14, end) == -1:
                raise ValueError("invalid public symbol")
            name = records[pos + 14:end].split(b"\0", 1)[0]
            offset, section = struct.unpack_from("<IH", records, pos + 8)
            if 1 <= section <= len(pe.sections):
                rva = pe.sections[section - 1].VirtualAddress + offset
                result.setdefault(name, set()).add(rva)
        pos = end
    return result


def method(pe, address):
    """Limit decoding to this function's x64 runtime function entry."""
    section = pe.get_section_by_rva(address)
    if not section or not section.IMAGE_SCN_MEM_EXECUTE:
        raise ValueError("method outside executable code")
    table = pe.OPTIONAL_HEADER.DATA_DIRECTORY[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXCEPTION"]]
    entries = pe.get_data(table.VirtualAddress, table.Size)
    parts = set()
    stop = address
    for entry in struct.iter_unpack("<III", entries):
        begin, end, unwind = entry
        if begin < address:
            continue
        if begin != stop or (parts and _parent(pe, unwind) not in parts):
            break
        if end <= begin or end - address > 65536:
            raise ValueError("invalid function extent")
        parts.add(entry)
        stop = end
    if parts and section.contains_rva(stop - 1):
        code = pe.get_data(address, stop - address)
        if len(code) == stop - address:
            return code
    raise ValueError("missing function extent")


def _parent(pe, unwind):
    # UNW_FLAG_CHAININFO links split prologues and saved-register regions.
    version_flags, _, codes, _ = pe.get_data(unwind, 4)
    if version_flags & 0x20:
        tail = unwind + 4 + 4 * ((codes + 1) // 2)
        return struct.unpack("<III", pe.get_data(tail, 12))
    return None
