"""Linux loopback benchmark. Always starts its own tracker. No external targets."""
import argparse
import os
import socket
import statistics
import struct
import subprocess
import tempfile
import time
import xml.etree.ElementTree as ET
from pathlib import Path
from urllib.request import build_opener, ProxyHandler

HOST = "127.0.0.1"
BATCH = 32
http = build_opener(ProxyHandler({}))


def cpu(pid):
    fields = Path(f"/proc/{pid}/stat").read_text().split()
    return (int(fields[13]) + int(fields[14])) / os.sysconf("SC_CLK_TCK")


def measure(binary, count, workers):
    with socket.socket() as tcp:
        tcp.bind((HOST, 0))
        port = tcp.getsockname()[1]
    url = f"http://{HOST}:{port}/stats?mode=everything"
    with tempfile.NamedTemporaryFile("w", suffix=".conf") as conf:
        conf.write(f"listen.udp.workers {workers}\n")
        conf.flush()
        process = subprocess.Popen([str(Path(binary).resolve()), "-i", HOST, "-p", str(port),
                                    "-P", str(port), "-A", HOST, "-f", conf.name])
        time.sleep(.2)
    try:
        assert process.poll() is None
        with socket.socket(type=socket.SOCK_DGRAM) as sock:
            sock.settimeout(1)
            sock.connect((HOST, port))
            sock.send(struct.pack("!QII", 0x41727101980, 0, 42))
            reply = sock.recv(64)
            assert reply[:8] == struct.pack("!II", 0, 42)
            connection = reply[8:16]
            before = cpu(process.pid)
            time.sleep(.5)
            print("idle after connect %.1f%% of one CPU" % (200 * (cpu(process.pid)-before)))
            for mode in ("insert", "renew", "hot"):
                times = []
                usage = cpu(process.pid)
                started = time.perf_counter()
                for i in range(0, count, BATCH):
                    packets = []
                    for j in range(i, i + BATCH):
                        key = (j * 2654435761) & 0xffffffff
                        peer = 6881
                        if mode == "hot":
                            key = 0xffffffff
                            peer = 1024 + (j * 7919) % 50000
                        packets.append(struct.pack("!8sIII16x20xQQQIIIIH", connection,
                                                  1, j, key, 0, j % 2, 0, 0, 0, 0, 50, peer))
                    start = time.perf_counter_ns()
                    for packet in packets:
                        sock.send(packet)
                    pending = set(range(i, i + BATCH))
                    for _ in packets:
                        response = sock.recv(2048)
                        action, ident = struct.unpack_from("!II", response)
                        assert action == 1 and len(response) >= 20
                        pending.remove(ident)
                    times.append((time.perf_counter_ns() - start)/1000)
                print("%s %.0f req/s wall, %.0f req/s batch I/O, p99 batch %.0f us, server CPU %.2f us/req" %
                      (mode, count/(time.perf_counter()-started), count*1e6/sum(times), sorted(times)[int(len(times)*.99)],
                       (cpu(process.pid)-usage)*1e6/count))
        rss = next(x for x in Path(f"/proc/{process.pid}/status").read_text().splitlines()
                   if x.startswith("VmRSS:"))
        times = []
        for _ in range(31):
            start = time.perf_counter_ns()
            with http.open(url, timeout=3) as r:
                data = r.read()
            times.append((time.perf_counter_ns()-start)/1000)
            stats = ET.fromstring(data)
            assert int(stats.findtext("torrents/count_iterator")) == count + 1
            assert int(stats.findtext("peers/count")) == count + min(count, 50000)
            assert int(stats.findtext("seeds/count")) == (count + min(count, 50000))//2
            assert int(stats.findtext("connections/udp/announce")) == count*3
        print("stats median %.0f us, max %.0f us," % (statistics.median(times), max(times)), rss)
    finally:
        process.terminate()
        process.wait(timeout=5)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("binary", nargs="?", default="./opentracker-public")
    parser.add_argument("--count", type=int, default=200000)
    parser.add_argument("--workers", type=int, default=1)
    args = parser.parse_args()
    if not 3200 <= args.count <= 2000000 or args.count % BATCH:
        parser.error("count must be a multiple of 32 between 3200 and 2000000")
    measure(args.binary, args.count, args.workers)
