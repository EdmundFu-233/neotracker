"""tools/ot-block against a running opentracker-public."""

import base64
import signal
import subprocess
import sys
import tempfile
from pathlib import Path

from dashboard import HOST, ROOT, get, port, wait_for

V1 = bytes(range(1, 21))
OTHER = b"\xaa" * 20
V2 = bytes(range(100, 132))


def main():
    with tempfile.TemporaryDirectory() as directory:
        conf, blacklist = Path(directory) / "tracker.conf", Path(directory) / "blacklist"
        p = port()
        source = f"http://{HOST}:{p}/stats?mode=everything"
        listen = f"listen.tcp_udp {HOST}:{p}\naccess.stats {HOST}\n"
        conf.write_text(listen + f"access.blacklist {blacklist}\n")

        def run(*args, stdin="", works=True):
            done = subprocess.run([sys.executable, ROOT / "tools/ot-block", *args, "-f", conf, "-s", source],
                                  input=stdin, capture_output=True, text=True, timeout=30)
            assert (done.returncode == 0) == works, (args, done)
            return done.stdout + done.stderr

        def refused(info_hash):
            query = "".join("%%%02x" % b for b in info_hash[:20])
            return b"not authorized" in get(f"http://{HOST}:{p}/announce?info_hash={query}&port=6881&left=0&compact=1")

        # Before the tracker is there the entry is kept for when it starts
        assert "no tracker running" in run("add", OTHER.hex(), works=False)
        tracker = subprocess.Popen([ROOT / "opentracker-public", "-f", conf], stderr=subprocess.DEVNULL)
        try:
            wait_for(tracker, source)
            assert refused(OTHER) and not refused(V1) and not refused(V2)

            magnet = f"magnet:?xt=urn:btih:{base64.b32encode(V1).decode()}&dn=a+name&xt=urn:btmh:1220{V2.hex()}&tr=udp%3A%2F%2Fexample.org"
            assert "3 blocked" in run("add", magnet, "-m", "DMCA 7,\nExample Ltd.")
            assert refused(V1) and refused(V2) and refused(OTHER)
            assert blacklist.stat().st_mode & 0o777 == 0o644
            listed = run("list").splitlines()
            assert len(listed) == 3 and listed[1].startswith(V1.hex()) and listed[1].endswith("Z DMCA 7, Example Ltd."), listed
            assert run("list", V2[:20].hex()).splitlines() == [listed[2]]

            # Twice is once, and nothing is changed if any of it makes no sense
            assert "already" in run("add", V1.hex().upper())
            before = blacklist.read_text()
            for bad in ("Some.Film.2026", V1.hex() + "0", "magnet:?dn=name", "magnet:?xt=urn:btih:12"):
                assert "Nothing was changed" in run("add", OTHER.hex(), bad, works=False)
            assert blacklist.read_text() == before

            blacklist.chmod(0o640)
            assert "1 blocked" in run("remove", "-", "-m", "counter notice", stdin=f"{V1.hex()}\n\n{V2.hex()}\n")
            assert blacklist.stat().st_mode & 0o777 == 0o640
            assert not refused(V1) and not refused(V2) and refused(OTHER)
            assert "counter notice, was: " + V1.hex() in blacklist.read_text()
            assert run("list").splitlines() == listed[:1]
            assert "2 blocked" in run("add", V1.hex()) and refused(V1)

            # The tracker was not restarted since the config changed
            conf.write_text(listen)
            assert "has no access.blacklist" in run("list", works=False)
            conf.write_text(listen + f"access.blacklist {blacklist}2\n")
            assert "NOT IN EFFECT" in run("add", V1.hex(), works=False)
            tracker.send_signal(signal.SIGHUP)
            assert tracker.poll() is None and refused(OTHER)
        finally:
            tracker.terminate()
            tracker.wait(timeout=5)
    print("ot-block OK")


if __name__ == "__main__":
    main()
