"""Loopback smoke test for the binaries produced by make public."""

import json
import socket
import struct
import subprocess
import tempfile
import time
from pathlib import Path
from urllib.request import urlopen

ROOT = Path(__file__).resolve().parents[1]
HOST = "127.0.0.1"


def port():
    with socket.socket() as sock:
        sock.bind((HOST, 0))
        return sock.getsockname()[1]


def get(url):
    with urlopen(url, timeout=3) as response:
        return response.read()


def wait_for(process, url):
    for _ in range(50):
        if process.poll() is not None:
            raise RuntimeError(f"{process.args[0]} stopped")
        try:
            return get(url)
        except OSError:
            time.sleep(0.1)
    raise TimeoutError(url)


def udp_test(address):
    with socket.socket(type=socket.SOCK_DGRAM) as sock:
        sock.settimeout(3)
        sock.connect(address)

        def exchange(connection, action, payload=b""):
            header = struct.pack("!QII", connection, action, 42)
            sock.send(header + payload)
            reply = sock.recv(2048)
            assert reply[:8] == header[8:]
            return reply[8:]

        connection, = struct.unpack("!Q", exchange(0x41727101980, 0))
        info_hash = b"u" * 20
        payload = struct.pack("!20s20sQQQIIIIH", info_hash, b"p" * 20,
                              0, 100, 0, 2, 0, 0, 0, 6882)
        exchange(connection, 1, payload)
        for _ in range(2):
            exchange(connection, 2, info_hash)


def main():
    with tempfile.TemporaryDirectory() as directory:
        conf = Path(directory) / "tracker.conf"
        p = port()
        conf.write_text(f"listen.tcp_udp {HOST}:{p}\naccess.stats {HOST}\n")
        geo = Path(directory) / "geo.csv"
        geo.write_text("127.0.0.0,127.255.255.255,NL\n")
        base = f"http://{HOST}:{p}"
        source = base + "/stats?mode=everything"
        tracker = subprocess.Popen([ROOT / "opentracker-public", "-f", conf])
        try:
            assert b"<stats>" in wait_for(tracker, source)
            query = "?info_hash=" + "t" * 20
            get(base + "/announce" + query + "&port=6881&left=0&compact=1")
            get(base + "/scrape" + query)
            udp_test((HOST, p))
            time.sleep(1.1)  # Rates of the first sample are averages over an uptime in whole seconds
            address = f"{HOST}:{port()}"
            web = subprocess.Popen([ROOT / "ot-dashboard", "-source", source,
                                    "-listen", address, "-interval", "10s",
                                    "-dmca", "dmca@example.org", "-geo", geo])
            try:
                api = f"http://{address}/api/status"
                data = json.loads(wait_for(web, api))
                for _ in range(30):
                    if data["Online"]:
                        break
                    time.sleep(0.1)
                    data = json.loads(get(api))
                assert data["Online"], data
                s = data["Stats"]
                assert s["Torrents"] == s["Peers"] == 2 and s["Seeds"] == 1, s
                assert s["TCP"] == s["UDP"] == s["Connect"] == 1, s
                assert s["Accept"] == 4, s
                assert s["TCPScrape"] == 1 and s["UDPScrape"] == 2, s
                run, rates = s["Runtime"], data["Rates"]
                assert run["Buckets"]["Count"] == 16384 and run["Buckets"]["Largest"] == 1, run
                assert run["UDP"]["Batches"] == sum(run["UDP"]["Latency"]) == s["Datagrams"] == 4, run
                assert len(run["Workers"]) == 1 and run["Process"]["PeakRSSKiB"] > 0, run
                assert rates["BatchSize"] == 1 and rates["HandleNS"] > 0 and rates["SendNS"] > 0, rates
                assert run["Version"] and run["Blacklist"] == 0, run
                # One announce in eight is sampled, and two were sent
                assert "Audience" not in data and data["DMCA"], data
                assert get(base + "/stats?mode=sources") == b""
                assert b"mailto:dmca@example.org" in get(f"http://{address}/dmca")
                for _ in range(7):
                    udp_test((HOST, p))
                assert get(base + "/stats?mode=sources") == b"0 1 1\n04000000007f0000 7070707070707070\n"
                print("HTTP, UDP and dashboard counters OK")
            finally:
                web.terminate()
                web.wait(timeout=5)
        finally:
            tracker.terminate()
            tracker.wait(timeout=5)


if __name__ == "__main__":
    main()
