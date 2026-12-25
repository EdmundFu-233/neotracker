"""Concurrent loopback stats, cancelled clients and UDP traffic during SIGINT."""
import concurrent.futures
import signal
import socket
import subprocess
import tempfile
import threading
import xml.etree.ElementTree as ET
from pathlib import Path

from dashboard import HOST, ROOT, get, port, udp_test, wait_for


def run(binary, workers):
    tracker_port = port()
    address = (HOST, tracker_port)
    base = f"http://{HOST}:{tracker_port}"
    stats = base + "/stats?mode=everything"
    with tempfile.TemporaryDirectory() as directory:
        conf = Path(directory) / "tracker.conf"
        conf.write_text(f"listen.udp.workers {workers}\nlisten.tcp_udp {HOST}:{tracker_port}\n")
        tracker = subprocess.Popen([ROOT / binary, "-f", conf, "-A", HOST],
                                   stderr=subprocess.DEVNULL if binary == "opentracker" else None)
        try:
            wait_for(tracker, stats)
            udp_test(address)

            def request(i):
                if i % 5 == 0:
                    with socket.create_connection(address, timeout=3) as client:
                        client.sendall(b"GET /stats?mode=everything HTTP/1.0\r\n\r\n")
                    return
                if binary == "opentracker" and i % 5 == 1:
                    assert b"u" * 20 in get(base + "/scrape")
                elif i % 5 == 2:
                    assert get(base + "/stats?mode=peer").startswith(b"1\n0\n")
                else:
                    xml = ET.fromstring(get(stats))
                    assert xml.findtext("peers/count") == "1"
                    assert xml.findtext("seeds/count") == "0"

            with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
                list(pool.map(request, range(1000)))

            # Interrupt while a client is still sending announces.
            active = threading.Event()
            done = threading.Event()

            def traffic():
                while not done.is_set():
                    try:
                        udp_test(address)
                        active.set()
                    except OSError:
                        return

            thread = threading.Thread(target=traffic)
            thread.start()
            try:
                assert active.wait(4)
                tracker.send_signal(signal.SIGINT)
                assert tracker.wait(timeout=3) == 0
            finally:
                done.set()
                thread.join()
            print(binary, "UDP workers", workers, "concurrency and SIGINT OK")
        finally:
            if tracker.poll() is None:
                tracker.kill()
                tracker.wait()


if __name__ == "__main__":
    run("opentracker-public", 0)
    run("opentracker-public", 1)
    run("opentracker", 1)
    run("opentracker", 2)
