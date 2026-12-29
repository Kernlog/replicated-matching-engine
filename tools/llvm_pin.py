#!/usr/bin/env python3
"""Prints the pins in tools/llvm.py for a release of LLVM, taken from its whole archive.

usage: tools/llvm_pin.py VERSION ARCHIVE    (LLVM-VERSION-Linux-X64.tar.xz from LLVM's GitHub release,
                                             with the .jsonl beside it that attests who built it)
Needs xz, and gh to check that attestation.
"""
import bisect
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

import llvm

version, archive = sys.argv[1:]
major = version.partition(".")[0]
root = f"LLVM-{version}-Linux-X64"
subprocess.run(["gh", "attestation", "verify", archive, "--bundle", f"{archive}.jsonl",
                "--repo", "llvm/llvm-project", "--source-ref", f"refs/tags/llvmorg-{version}"], check=True, stdout=sys.stderr)

listing = subprocess.run(["xz", "--robot", "--list", "-vv", archive], check=True, capture_output=True, text=True)
blocks = [[int(x) for x in line.split("\t")[4:7]] for line in listing.stdout.splitlines() if line.startswith("block")]
starts = [uncompressed for _, uncompressed, _ in blocks]

# Runs of neighbouring members that we want, as offsets into the decompressed archive.
wanted = [f"{root}/bin/clang-{major}", f"{root}/bin/lld", f"{root}/bin/llvm-ar", f"{root}/bin/llvm-symbolizer"]
runs = []
with tempfile.TemporaryDirectory() as temp, tarfile.open(archive, "r:xz") as tar:
    for member in tar:
        if member.name not in wanted and not f"{member.name}/".startswith(f"{root}/lib/clang/{major}/"):
            continue
        end = member.offset_data + (member.size + 511 & ~511 if member.isreg() else 0)
        if runs and runs[-1][1] == member.offset:
            runs[-1][1] = end
        else:
            runs.append([member.offset, end])
        member.name = member.name.partition("/")[2]
        tar.extract(member, temp, filter="data")
    for name, target in llvm.LINKS.items():
        (Path(temp) / "bin" / name).symlink_to(target.format(major))
    tree = llvm.tree_hash(Path(temp))

parts = []
for start, end in runs:
    first, last = bisect.bisect(starts, start) - 1, bisect.bisect(starts, end - 1) - 1
    parts.append((blocks[first][0], blocks[last][0] + blocks[last][2] - 1, start - starts[first], end - starts[first]))
print(f'VERSION = "{version}"')
print(f"SIZE_MB = {sum(last - first for first, last, _, _ in parts) // 1_000_000}")
print(f'TREE = "{tree}"')
print("PARTS = [", *(f"    {part}," for part in parts), "]", sep="\n")
