"""Optional online preparation of a local AudioSes survey cache."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
from http.client import HTTPException
from pathlib import Path
import sys
import tempfile
import urllib.request
import zlib

from symbols import image, publics
from survey import DLL, INDEX, INPUT_ERRORS, PDB, load_index, lookup_key, pe_key


INDEX_URL = "https://winbindex.m417z.com/data/by_filename_compressed/audioses.dll.json.gz"
SERVER = "https://msdl.microsoft.com/download/symbols"
DOWNLOAD_ERRORS = INPUT_ERRORS + (HTTPException,)


def download(url):
    limit = 16 * 1024 * 1024
    with urllib.request.urlopen(url, timeout=30) as response:
        data = response.read(limit + 1)
    if len(data) > limit:
        raise ValueError("download exceeds 16 MiB")
    return data


def store(path, data):
    with tempfile.TemporaryDirectory(dir=path.parent) as temp:
        staged = Path(temp) / path.name
        staged.write_bytes(data)
        staged.replace(path)


def collection_index(path):
    def read(source):
        index, _ = load_index(source)
        keys = sorted({lookup_key(info) for info in index.values()} - {None})
        if not keys:
            raise ValueError("no downloadable x64 AudioSes entries")
        return index, keys

    if path.exists():
        return read(path)
    with tempfile.TemporaryDirectory(dir=path.parent) as temp:
        staged = Path(temp) / path.name
        try:
            staged.write_bytes(download(INDEX_URL))
            result = read(staged)
            # Publish the complete file atomically without replacing a concurrent winner.
            path.hardlink_to(staged)
        except (OSError, HTTPException, EOFError, zlib.error, ValueError, RecursionError):
            # A peer may have published while we were downloading or validating.
            if not path.exists():
                raise
            return read(path)
        return result


def collect(cache, key, cached):
    try:
        if cached is None:
            data = download(f"{SERVER}/{DLL}/{key}/{DLL}")
            pe, pdb_key = image(data)
            if pe_key(pe) != key:
                raise ValueError("wrong PE timestamp or size")
            # A symbol-store key can map to multiple signed file revisions.
            # Store only by actual hash, never under an expected index hash.
            cached = cache / hashlib.sha256(data).hexdigest()
            cached.mkdir(exist_ok=True)
            store(cached / DLL, data)
        else:
            pe, pdb_key = image((cached / DLL).read_bytes())
        if (cached / PDB).is_file():
            publics(pe, pdb_key, (cached / PDB).read_bytes())
            return True
        data = download(f"{SERVER}/{PDB}/{pdb_key}/{PDB}")
        publics(pe, pdb_key, data)
        store(cached / PDB, data)
        return True
    except DOWNLOAD_ERRORS as exc:
        print(f"{key}: {exc}", file=sys.stderr)
        return False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cache", type=Path)
    args = parser.parse_args()
    cache = args.cache
    cache.mkdir(parents=True, exist_ok=True)
    index, keys = collection_index(cache / INDEX)
    cached = {}
    for path in sorted(cache.glob(f"*/{DLL}")):
        data = path.read_bytes()
        if path.parent.name != hashlib.sha256(data).hexdigest():
            raise ValueError(f"cached DLL hash mismatch: {path}")
        pe, _ = image(data)
        cached[pe_key(pe)] = path.parent
    print(f"{len(index)} x64 hashes, {len(keys)} distinct downloadable lookup keys")
    with ThreadPoolExecutor(max_workers=4) as pool:
        count = sum(pool.map(lambda key: collect(cache, key, cached.get(key)), keys))
    print(f"{count}/{len(keys)} keys cached with symbols. Run survey.py to check exact coverage.")
    return 0 if count else 1


if __name__ == "__main__":
    sys.exit(main())
