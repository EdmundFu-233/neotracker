"""Linux-only mixed workload on a private pair of loopback processes."""
import http.client
import json
import socket
import struct
import subprocess
import threading
import time
from contextlib import contextmanager
from pathlib import Path

from bench_local import BATCH, HOST, cpu
from dashboard import ROOT, port

SWARMS = 1_000_000
BATCHES = 125_000


@contextmanager
def service(name, *args):
    process = subprocess.Popen([ROOT / name, *args])
    try:
        time.sleep(.3)
        if process.poll() is not None:
            raise RuntimeError(f"{name} failed to start")
        yield process
    finally:
        process.terminate()
        process.wait(timeout=5)


def rss(process):
    status = Path(f"/proc/{process.pid}/status").read_text()
    return next(int(line.split()[1]) for line in status.splitlines() if line.startswith("VmRSS:"))


def p99(times):
    return sorted(times)[int(.99 * len(times))]


def workload(address):
    times = []
    with socket.socket(type=socket.SOCK_DGRAM) as sock:
        sock.settimeout(.2)
        sock.connect(address)
        sock.send(struct.pack("!QII", 0x41727101980, 0, 42))
        connection = sock.recv(64)[8:16]
        start = time.perf_counter()
        for i in range(BATCHES):
            ids = range(i * BATCH, (i + 1) * BATCH)
            packets = []
            for j in ids:
                key = ((j % SWARMS) * 2654435761) & 0xffffffff
                packets.append(struct.pack("!8sIII16x20xQQQIIIIH", connection,
                                           1, j, key, 0, j % 2, 0, 0, 0, 0, 50, 6881))
            begin = time.perf_counter()
            for packet in packets:
                sock.send(packet)
            pending = set(ids)
            for _ in ids:
                action, ident = struct.unpack_from("!II", sock.recv(2048))
                assert action == 1
                pending.remove(ident)
            times.append((time.perf_counter() - begin) * 1000)
            delay = start + .001 * (i + 1) - time.perf_counter()
            if delay > 0:
                time.sleep(delay)
    print("UDP replies", BATCHES * BATCH, "seconds", time.perf_counter()-start,
          "p99 batch ms", p99(times))


def main():
    tracker_port = port()
    source = f"http://{HOST}:{tracker_port}/stats?mode=everything"
    stop = threading.Event()
    samples, latency, errors = [], [], []

    def monitor():
        client = http.client.HTTPConnection(HOST, web_port, timeout=2)
        while not stop.is_set():
            try:
                start = time.perf_counter()
                client.request("GET", "/api/status")
                data = json.loads(client.getresponse().read())
                latency.append((time.perf_counter() - start) * 1000)
                if not data["Online"]:
                    errors.append("offline")
                elif not samples or data["Updated"] != samples[-1][0]:
                    s = data["Stats"]
                    samples.append((data["Updated"], s["UDP"], s["Torrents"], s["Peers"],
                                    s["Seeds"], rss(tracker), rss(web)))
                    print(samples[-1], flush=True)
            except (OSError, ValueError, http.client.HTTPException) as exc:
                errors.append(str(exc))
            stop.wait(.02)
        client.close()

    with service("opentracker-public", "-i", HOST, "-p", str(tracker_port),
                 "-P", str(tracker_port), "-A", HOST) as tracker:
        web_port = port()
        with service("ot-dashboard", "-source", source, "-interval", "10s",
                     "-listen", f"{HOST}:{web_port}") as web:
            print("Unix time, announces, torrents, peers, seeds, tracker KiB, dashboard KiB")
            thread = threading.Thread(target=monitor)
            thread.start()
            try:
                workload((HOST, tracker_port))
                print("CPU seconds", cpu(tracker.pid), cpu(web.pid))
                time.sleep(11)  # Include one final dashboard poll after traffic stops.
            finally:
                stop.set()
                thread.join()
            print("dashboard requests", len(latency), "p99 ms", p99(latency))
            assert not errors, errors[:5]
            assert samples[-1][1:5] == (BATCHES * BATCH, SWARMS, SWARMS, SWARMS // 2)


if __name__ == "__main__":
    main()
