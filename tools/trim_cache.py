#!/usr/bin/env python3
"""Deletes from bazel-remote's cache what the builds in its log did not use, and prints a hash of the rest.

usage: tools/trim_cache.py CACHE LOG

An action's result names its outputs by hash. A result that no build asked for stays if everything it
names does: what headers a compile read is stored that way, and only pull requests ask for it.
"""
import hashlib
import re
import sys
from pathlib import Path

USED = re.compile(r"GRPC AC (?:GET|PUT) ([0-9a-f]{64}) OK|PUT 200 +\S+ +/ac/([0-9a-f]{64})")


def digest(path):
    return path.name[:64]


def trim(cache, log):
    used = {grpc or http for grpc, http in USED.findall(log)}
    results = {path: set(re.findall(r"[0-9a-f]{64}", path.read_bytes().decode("latin-1"))) for path in cache.glob("ac.v2/*/*")}
    wanted = set().union(*(names for path, names in results.items() if digest(path) in used))
    if not wanted:
        sys.exit("tools/trim_cache.py: the log names no result that is in the cache")
    kept = [path for path, names in results.items() if digest(path) in used or (names and names <= wanted)]
    kept += [path for path in cache.glob("cas.v2/*/*") if digest(path) in wanted]
    for path in set(cache.glob("*.v2/*/*")) - set(kept):
        path.unlink()
    return hashlib.sha256("".join(sorted(map(digest, kept))).encode()).hexdigest()[:16]


if __name__ == "__main__":
    print(trim(Path(sys.argv[1]), Path(sys.argv[2]).read_text(errors="replace")))
