"""Offline x64 AudioSes survey. See README.md for cache preparation and limits."""

import argparse
from collections import Counter, defaultdict
from dataclasses import asdict
import gzip
import hashlib
import io
import json
from pathlib import Path
import re
import struct
import sys

import pefile

from layout import analyze, named_tables
from symbols import image, publics


INDEX = "audioses.json.gz"
MAX_INDEX_BYTES = 16 * 1024 * 1024
DLL = "AudioSes.dll"
PDB = "audioses.pdb"
INPUT_ERRORS = (ValueError, OSError, struct.error, pefile.PEFormatError)


def read_index_bytes(stream, form):
    data = stream.read(MAX_INDEX_BYTES + 1)
    if len(data) > MAX_INDEX_BYTES:
        raise ValueError(f"{form} index exceeds {MAX_INDEX_BYTES} bytes")
    return data


def load_index(path):
    # Hash and parse the same snapshot, even if the file is replaced during analysis.
    with path.open("rb") as f:
        snapshot = read_index_bytes(f, "compressed")
    with gzip.open(io.BytesIO(snapshot), "rb") as f:
        expanded = read_index_bytes(f, "expanded")
    rows = json.loads(expanded.decode("utf-8"))
    if not isinstance(rows, dict):
        raise ValueError("invalid index object")
    result = {}
    for digest, row in rows.items():
        if not isinstance(row, dict) or not isinstance(row.get("fileInfo", {}), dict):
            raise ValueError("invalid index record")
        info = row.get("fileInfo", {})
        if info.get("machineType") != 0x8664:
            continue
        if not re.fullmatch("[0-9a-f]{64}", digest) or info.get("sha256", digest) != digest:
            raise ValueError("invalid index SHA-256")
        if not isinstance(info.get("version"), str):
            info["version"] = ""
        result[digest] = info
    if not result:
        raise ValueError("no x64 AudioSes entries")
    return result, hashlib.sha256(snapshot).hexdigest()


def lookup_key(info):
    size = info.get("virtualSize")
    if not size:
        return None
    timestamp = info.get("timestamp")
    if not isinstance(size, int) or not isinstance(timestamp, int):
        raise ValueError("invalid index timestamp or image size")
    return f"{timestamp:08X}{size:x}"


def pe_key(pe):
    return f"{pe.FILE_HEADER.TimeDateStamp:08X}{pe.OPTIONAL_HEADER.SizeOfImage:x}"


def version(pe):
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_RESOURCE"]])
    fixed = getattr(pe, "VS_FIXEDFILEINFO", [])
    if len(fixed) != 1:
        raise ValueError("missing or ambiguous version resource")
    ms, ls = fixed[0].FileVersionMS, fixed[0].FileVersionLS
    return f"{ms >> 16}.{ms & 65535}.{ls >> 16}.{ls & 65535}"


def inspect(path, index, keys, row):
    data = (path / DLL).read_bytes()
    if hashlib.sha256(data).hexdigest() != path.name:
        raise ValueError("cached DLL hash mismatch")
    pe, key = image(data)
    if path.name in index:
        expected = lookup_key(index[path.name])
        if expected and pe_key(pe) != expected:
            raise ValueError("index timestamp/size mismatch")
    elif pe_key(pe) not in keys:
        raise ValueError("alternate outside selected index")
    row.update(version=version(pe), codeview=key, lookup=pe_key(pe))
    if not (path / PDB).is_file():
        raise ValueError("missing PDB")
    pdb = (path / PDB).read_bytes()
    symbols = publics(pe, key, pdb)
    row.update(pdb_sha256=hashlib.sha256(pdb).hexdigest(), named_tables=named_tables(symbols))
    fields = analyze(pe, symbols)
    row.update(fields=asdict(fields), status="partial" if fields.activity is None else "candidate")


def summarize(rows):
    groups = defaultdict(list)
    for row in rows:
        if "fields" in row:
            groups[tuple(sorted(row["fields"].items()))].append(row)
    result = []
    for key, members in groups.items():
        # Count actual images once. Never use an alternate to fill a missing indexed row.
        builds = Counter(r["version"].split(".")[2] for r in members)
        result.append({
            "fields": dict(key),
            "images": len(members),
            "indexed": sum(r["source"] == "indexed" for r in members),
            "all_table_names": sum(len(r["named_tables"]) == 3 for r in members),
            "builds": dict(sorted(builds.items())),
        })
    return sorted(result, key=lambda g: (min(g["builds"]), g["fields"]["share_mode"]))


def survey(cache, include_alternates):
    index, index_sha256 = load_index(cache / INDEX)
    keys = {lookup_key(i) for i in index.values()} - {None}
    digests = set(index)
    if include_alternates:
        digests.update(p.name for p in cache.iterdir() if re.fullmatch("[0-9a-f]{64}", p.name)
                       and (p / DLL).is_file())
    rows = []
    for digest in sorted(digests):
        path = cache / digest
        row = {"sha256": digest, "source": "indexed" if digest in index else "alternate"}
        rows.append(row)
        if digest in index:
            info = index[digest]
            row.update(index_version=info["version"].partition(" ")[0], lookup=lookup_key(info))
        try:
            if not (path / DLL).is_file():
                raise ValueError("missing exact DLL" if row.get("lookup") else "missing index image size")
            inspect(path, index, keys, row)
        except INPUT_ERRORS as exc:
            row.update(status="unresolved", reason=str(exc))
    return {
        "index_sha256": index_sha256,
        "indexed": len(index),
        "groups": summarize(rows),
        "rows": rows,
    }


def display(report):
    rows, groups = report["rows"], report["groups"]
    counts = Counter(r["status"] for r in rows)
    partial = sum(g["fields"]["activity"] is None for g in groups)
    exact = sum(g["indexed"] for g in groups)
    total = sum(g["images"] for g in groups)
    print(f"Analyzed {total} images ({exact}/{report['indexed']} indexed x64 hashes "
          f"plus {total - exact} alternate revisions)")
    print(f"{counts['candidate']} candidates in {len(groups) - partial} four-field groups, "
          f"{counts['partial']} partial results in {partial} groups")
    print("Images  Indexed  All names  Fields (parent/format/mode/activity)  DLL builds (counts)")
    for g in groups:
        fields = [g["fields"][k] for k in ("parent", "format", "share_mode", "activity")]
        layout = "/".join("?" if x is None else hex(x) for x in fields)
        builds = ", ".join(f"{n} ({c})" for n, c in g["builds"].items())
        print(f"{g['images']:6}  {g['indexed']:7}  {g['all_table_names']:9}  {layout:36}  {builds}")
    for reason, count in Counter(r["reason"] for r in rows if "reason" in r).items():
        print(f"Unresolved ({count}): {reason}")
    print("Static evidence only. No runtime support is implied.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cache", type=Path)
    parser.add_argument("--include-alternates", action="store_true",
                        help="also report different revisions returned for indexed lookup keys")
    parser.add_argument("--json", type=Path, help="write the full per-image report")
    args = parser.parse_args()
    try:
        report = survey(args.cache, args.include_alternates)
        display(report)
        if args.json:
            args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    except (OSError, EOFError, ValueError) as exc:
        parser.error(str(exc))
    return 0 if report["groups"] else 1


if __name__ == "__main__":
    sys.exit(main())
