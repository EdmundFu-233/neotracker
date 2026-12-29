"""What compiling for a certain CPU is worth on this machine.

  python3 tests/bench_arch.py x86-64 x86-64-v3 native

Builds opentracker-public once for every -march given, in a temporary
directory, and has each answer announces over loopback, taking turns. Takes a
minute for three of them and keeps two CPUs busy, so another tracker on this
machine may lose requests meanwhile.
"""

import os
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ElementTree
from pathlib import Path

from dashboard import HOST, ROOT, get, port, wait_for

ROUNDS, TORRENTS = 5, 200000


def figures(source):
    x = ElementTree.fromstring(get(source))
    number = lambda path: int(x.findtext(path))
    return (number("connections/udp/overall"), number("runtime/udp/handle_ns"),
            1000 * (number("runtime/process/user_us") + number("runtime/process/system_us")))


def main():
    names = sys.argv[1:] or ["x86-64", "x86-64-v3", "native"]
    with tempfile.TemporaryDirectory() as directory:
        directory = Path(directory)
        directory.chmod(0o755)  # the tracker may drop its privileges
        load = directory / "udp_load"
        subprocess.run([os.environ.get("CC", "cc"), "-O2", "-pthread", "-o", load, ROOT / "tests/udp_load.c"], check=True)
        for name in names:
            tree = directory / name
            for part in ("src", "Mk"):
                shutil.copytree(ROOT / part, tree / part)
            shutil.copy(ROOT / "Makefile", tree)
            subprocess.run(["make", "-s", "opentracker-public", f"CFLAGS=-O3 -march={name}"], cwd=tree, check=True)
        results = {name: [] for name in names}
        for turn in range(ROUNDS):
            for name in names[turn % len(names):] + names[:turn % len(names)]:
                p = str(port())
                source = f"http://{HOST}:{p}/stats?mode=everything"
                tracker = subprocess.Popen([directory / name / "opentracker-public", "-i", HOST, "-p", p, "-P", p, "-A", HOST],
                                           stderr=subprocess.DEVNULL)
                try:
                    wait_for(tracker, source)
                    run = lambda seconds: subprocess.run([load, HOST, p, "2", str(seconds), str(TORRENTS), "32"],
                                                         check=True, stdout=subprocess.DEVNULL)
                    run(1)
                    before = figures(source)
                    run(2)
                    requests, handling, cpu = (b - a for a, b in zip(before, figures(source)))
                    results[name].append((handling / requests, cpu / requests))
                finally:
                    tracker.terminate()
                    tracker.wait()
        print(f"{'-march':<16}{'tracker code':>20}{'with the kernel':>20}   ns per announce, median (range)")
        for name, runs in results.items():
            print(f"{name:<16}" + "".join(f"{statistics.median(r):>8.0f} ({min(r):.0f}-{max(r):.0f})".rjust(20) for r in zip(*runs)))


if __name__ == "__main__":
    main()
