"""Run both lookup modes on private seed copies, and print paired handler timings."""
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve())
seed = Path(sys.argv[2]).resolve()


def run(mode, args):
    with tempfile.TemporaryDirectory() as directory:
        database = Path(directory) / "feed.db"
        shutil.copyfile(seed, database)
        command = [binary, "--bench", str(database), *args] if args else [binary, str(database)]
        result = subprocess.run(
            command, env={**os.environ, "AUTHOR_CURSORS": str(mode)},
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
        )
        if result.returncode:
            sys.exit(result.stdout or f"{command[0]} exited {result.returncode}")
        if not args:
            print(result.stdout.strip(), flush=True)
            return
        match = re.search(r"^\S[^\n]*?\s+([0-9]+) ns/op\s+\(", result.stdout, re.MULTILINE)
        if not match:
            sys.exit(f"missing timing in output:\n{result.stdout}")
        return int(match[1])


for mode in (0, 1):
    run(mode, [])

for label, kind in (("feed", "0"), ("mixed", "4")):
    ratios = []
    for pair, order in enumerate(((0, 1), (1, 0), (1, 0), (0, 1)), 1):
        times = {mode: run(mode, ["60000", kind, "k6"]) for mode in order}
        ratios.append(times[1] / times[0])
        print(f"author timings {label} pair {pair}: control={times[0]} slots={times[1]} ns/op", flush=True)
    reduction = 100 * (1 - statistics.median(ratios))
    print(f"author timings {label}: median paired time reduction {reduction:.1f}%", flush=True)
