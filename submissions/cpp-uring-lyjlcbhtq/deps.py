"""Fetch original, pinned SQLite and yyjson sources. No executables."""
from pathlib import Path
import hashlib
import os
import shutil
import sys
import time
import urllib.request
import zipfile

build = Path(sys.argv[1]).resolve()
downloads = Path(os.environ.get("CONTEST_DOWNLOADS", build)).resolve()
build.mkdir(exist_ok=True, parents=True)
downloads.mkdir(exist_ok=True, parents=True)


def download(url, filename, integrity):
    target = downloads / filename
    if target.exists() and integrity(target):
        return target
    pending = target.with_suffix(target.suffix + ".part")
    for attempt in range(3):
        try:
            with urllib.request.urlopen(url, timeout=40) as src, pending.open("wb") as f:
                if not src.geturl().startswith("https://"):
                    raise RuntimeError("Unexpected scheme")
                shutil.copyfileobj(src, f, 131072)
            if not integrity(pending):
                raise ValueError(f"Digest mismatch: {filename}")
            pending.replace(target)
            return target
        except OSError:
            if attempt == 2:
                raise
            time.sleep(1 + attempt)


def stock_sqlite(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha3_256").hexdigest() == "d1ae05ff834bde94ce8d795034d3727ea12fae09711b96703539ba580b824214"


def sha256(size, digest):
    def check(path):
        if path.stat().st_size != size:
            return False
        with path.open("rb") as src:
            return hashlib.file_digest(src, "sha256").hexdigest() == digest
    return check


archive = download("https://www.sqlite.org/2026/sqlite-amalgamation-3550000.zip",
                   "sqlite-amalgamation-3550000.zip", stock_sqlite)
with zipfile.ZipFile(archive) as z:
    for name in ("sqlite3.c", "sqlite3.h"):
        with z.open(archive.stem + "/" + name) as src, (build / name).open("wb") as out:
            shutil.copyfileobj(src, out, 131072)
        print("SQLite 3.55.0", name)
for name, size, digest in [
    ("yyjson.c", 424765, "d2d58ef0a3b2267862dc363832c4f3185fd375aea933d5d3419d1a940d6ece2e"),
    ("yyjson.h", 330896, "ef803cda5c06b8962face6dfa39c3284b3bcf3e73f4d7317664690cc779679ca"),
]:
    url = "https://raw.githubusercontent.com/ibireme/yyjson/6447536015f3d600f3d65323b10976103b337ca7/src/" + name
    source = download(url, "0.13.0-" + name, sha256(size, digest))
    shutil.copyfile(source, build / name)
    print("yyjson 0.13.0", name)
