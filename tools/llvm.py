#!/usr/bin/env python3
"""Prints where the clang that Linux builds use is, and fetches it the first time.

It is LLVM's own release, which compiles faster than the distribution's because LLVM builds it with
profile feedback. The archive is 2 GB of xz blocks that each decompress alone, so this reads only the
blocks with the files we need. TREE covers every one of those files, whatever the server sent.

usage: tools/llvm.py            the directory; bin/clang++, bin/ld.lld and bin/llvm-ar are in it
       tools/llvm.py packages   the Ubuntu 24.04 packages this clang needs to run and to link
"""
import hashlib
import os
import shutil
import subprocess
import sys
from pathlib import Path

# tools/llvm_pin.py prints these four for another version.
VERSION = "20.1.8"
SIZE_MB = 134
TREE = "8f788b7f40d2c0170e239e115586980308d8c3d6016445127585be7926094712"
# First byte, last byte, and where in the decompressed blocks the files start and end.
PARTS = [
    (59109428, 77529731, 17016832, 101420544),
    (751232988, 755636839, 3877376, 14349312),
    (1120453124, 1130008459, 15150592, 63789056),
    (1237115236, 1274429987, 2048000, 192354816),
    (1898223080, 1962780839, 13371904, 277615104),
]

# The C and C++ libraries, at their newest, then what the tools load and fetching needs.
PACKAGES = """libc6 libc6-dev libgcc-14-dev libgcc-s1 libstdc++-14-dev libstdc++6 linux-libc-dev
              libxml2 zlib1g python3 ca-certificates""".split()

URL = "https://github.com/llvm/llvm-project/releases/download/llvmorg-{0}/LLVM-{0}-Linux-X64.tar.xz"
LINKS = {"clang": "clang-{}", "clang++": "clang", "ld.lld": "lld"}


def tree_hash(root):
    files = sorted(p for p in root.rglob("*") if p.is_symlink() or p.is_file())
    listing = hashlib.sha256()
    for path in files:
        if path.is_symlink():
            what = os.readlink(path)
        else:
            digest = hashlib.sha256()
            with path.open("rb") as f:
                while chunk := f.read(1 << 20):
                    digest.update(chunk)
            what = f"{digest.hexdigest()} {os.access(path, os.X_OK)}"
        listing.update(f"{path.relative_to(root)} {what}\n".encode())
    return listing.hexdigest()


def download(url, first, last):
    import http.client
    import time
    import urllib.request

    for attempt in range(5):
        try:
            request = urllib.request.Request(url, headers={"Range": f"bytes={first}-{last}"})
            with urllib.request.urlopen(request, timeout=30) as response:
                if response.status != 206:
                    raise OSError("the server ignored the requested range")
                while chunk := response.read(1 << 20):
                    first += len(chunk)
                    yield chunk
            if first > last:
                return
            error = OSError("the connection closed early")
        except (OSError, http.client.HTTPException) as e:
            error = e
        time.sleep(attempt)
    raise error


def unpack(part, to):
    import lzma
    import tarfile

    first, last, start, end = part
    blocks = to / f"{first}.tar"
    with blocks.open("w+b") as f:
        # The header of an xz file, then only some of its blocks: the decoder never asks for the rest.
        decoder = lzma.LZMADecompressor()
        decoder.decompress(b"\xfd7zXZ\0\0\x04\xe6\xd6\xb4F")
        for chunk in download(URL.format(VERSION), first, last):
            f.write(decoder.decompress(chunk))
        f.truncate(end)
        f.seek(start)
        with tarfile.open(fileobj=f, mode="r:") as tar:
            for member in tar:
                member.name = member.name.partition("/")[2]
                tar.extract(member, to, filter="data")
    blocks.unlink()


def fetch(home):
    import fcntl
    from concurrent.futures import ThreadPoolExecutor

    home.parent.mkdir(parents=True, exist_ok=True)
    with (home.parent / "lock").open("w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if home.exists():
            return
        partial = home.parent / "partial"
        shutil.rmtree(partial, ignore_errors=True)
        (partial / "bin").mkdir(parents=True)
        print(f"tools/llvm.py: fetching clang {VERSION}, {SIZE_MB} MB", file=sys.stderr)
        try:
            with ThreadPoolExecutor() as pool:
                try:
                    list(pool.map(lambda part: unpack(part, partial), PARTS))
                except KeyboardInterrupt:
                    os._exit(130)  # leaving the pool would wait for the downloads
            for name, target in LINKS.items():
                (partial / "bin" / name).symlink_to(target.format(VERSION.partition(".")[0]))
            if tree_hash(partial) != TREE:
                raise OSError("checksum mismatch")
            for tool in ("clang++", "ld.lld", "llvm-ar"):
                run = subprocess.run([partial / "bin" / tool, "--version"], capture_output=True, text=True)
                if run.returncode != 0:
                    raise OSError(run.stderr.strip())
            partial.rename(home)
        finally:
            shutil.rmtree(partial, ignore_errors=True)


def main():
    if sys.argv[1:] == ["packages"]:
        print(*PACKAGES)
        return
    cache = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache")
    home = cache / "rme-llvm" / f"{VERSION}-{TREE[:8]}"
    if not home.exists():
        try:
            fetch(home)
        except Exception as e:
            sys.exit(f"tools/llvm.py: cannot fetch clang {VERSION} into {home.parent}: {e}\n"
                     "It runs on Ubuntu 24.04 with the packages that `tools/llvm.py packages` lists.\n"
                     "RME_CXX=clang++-18 builds with the distribution's compiler instead.")
    print(home)


if __name__ == "__main__":
    main()
