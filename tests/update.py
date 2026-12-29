"""tools/ot-update and the state files, with something that stands in for systemd."""

import json
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from dashboard import HOST, ROOT, get, port, wait_for

# Runs what the file named like the unit says, and remembers its process
SYSTEMCTL = """#!%s
import os, signal, subprocess, sys, time
here = os.path.dirname(os.path.abspath(__file__))
verb, unit = sys.argv[1], sys.argv[-1]
argv, pid = open(os.path.join(here, unit)).read().split(), os.path.join(here, unit + ".pid")
def alive():  # one that is gone may stay as a zombie, if nobody waits for it
    return os.path.exists(pid) and subprocess.run(["ps", "-o", "stat=", "-p", open(pid).read()], stdout=subprocess.PIPE, text=True).stdout.strip()[:1] not in ("", "Z")
if verb == "reset-failed": sys.exit("Unit %%s not loaded." %% unit)  # what systemd says of one that is stopped
if verb == "show":
    if "ExecStart" in sys.argv:
        print("{ path=%%s ; argv[]=%%s ; ignore_errors=no ; start_time=[n/a] ; pid=0 }" %% (argv[0], " ".join(argv)))
    if "ActiveState" in sys.argv: print("ActiveState=" + ("active" if alive() else "failed"))
    if "NRestarts" in sys.argv: print("NRestarts=0")
if os.path.exists(os.path.join(here, "slow-" + verb)): time.sleep(1)
if verb in ("stop", "restart") and alive():
    os.kill(int(open(pid).read()), signal.SIGTERM)
    while alive(): time.sleep(0.005)
if verb in ("start", "restart"):
    log = open(os.path.join(here, unit + ".log"), "a")
    process = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=log, stderr=log, start_new_session=True)
    open(pid, "w").write(str(process.pid))
"""


def main():
    with tempfile.TemporaryDirectory() as directory:
        here = Path(directory).resolve()
        (here / "opt").mkdir()
        systemctl = here / "systemctl"
        systemctl.write_text(SYSTEMCTL % sys.executable)
        systemctl.chmod(0o755)
        environment = dict(os.environ, PATH=f"{here}:{os.environ['PATH']}")

        p, web = port(), f"{HOST}:{port()}"
        source, api = f"http://{HOST}:{p}/stats?mode=everything", f"http://{web}/api/status"
        conf, state, installed = here / "tracker.conf", here / "state", here / "opt/opentracker-public"
        listen = f"listen.tcp_udp {HOST}:{p}\naccess.stats {HOST}\n"
        conf.write_text(listen)
        for name in ("opentracker-public", "ot-dashboard"):
            shutil.copy(ROOT / name, here / "opt" / name)
        (here / "neotracker").write_text(f"{installed} -f {conf}")
        (here / "neotracker-dashboard").write_text(f"{here}/opt/ot-dashboard -source {source} -listen {web} -interval 10s -state {here}/charts")

        def service(*args):
            subprocess.run([systemctl, *args], check=True)

        def run(*args, works=True):
            done = subprocess.run([sys.executable, ROOT / "tools/ot-update", "-s", source, "--watch", "0.5", "--timeout", "3", *args],
                                  env=environment, capture_output=True, text=True, timeout=60)
            assert (done.returncode == 0) == works, (args, done, (here / "neotracker.log").read_text())
            return done.stdout + done.stderr

        class Tracker:
            args = ["opentracker-public"]
            poll = staticmethod(lambda: None)

        def announce(number, **more):
            query = "".join(f"&{key}={value}" for key, value in more.items())
            return get(f"http://{HOST}:{p}/announce?info_hash={'u' * 20}&port={number}&left=1&compact=1{query}")

        def peers():
            return int(get(source).split(b"<peers>")[1].split(b"<count>")[1].split(b"<")[0])

        try:
            service("start", "neotracker")
            wait_for(Tracker, source)
            for number in range(1, 4):
                announce(number)

            # One that does not save, as before this feature
            assert "not going to save its 3 peers" in run(ROOT / "opentracker-public", works=False)
            assert peers() == 3
            conf.write_text(listen + f"tracker.state_file {state}\n")
            assert "not going to save its 3 peers" in run(ROOT / "opentracker-public", works=False)
            run(ROOT / "opentracker-public", "--lose-peers")
            assert peers() == 0
            for number in range(1, 41):
                announce(number)

            service("start", "neotracker-dashboard")
            wait_for(Tracker, api)
            for _ in range(50):
                before = json.loads(get(api))
                if before["Online"]:
                    break
                time.sleep(0.1)
            assert before["Stats"]["Peers"] == 40 and before["Stats"]["Runtime"]["StateKept"] == 1, before

            said = run(ROOT / "opentracker-public", "--dashboard", ROOT / "ot-dashboard")
            assert "knows 40 peers of 1 torrents" in said and "Warning" not in said and "dashboard was updated" in said, said
            assert peers() == 40 and len(announce(1, numwant=100).split(b"5:peers")[1]) >= 39 * 6
            after = json.loads(wait_for(Tracker, api))
            # The page merges samples that are close to each other, the file does not
            charts = json.loads((here / "charts").read_text())["Points"]
            assert charts[0] == before["History"]["1"][0], (charts, before)
            assert after["Stats"] is None or after["Stats"]["TCP"] >= before["Stats"]["TCP"], after
            left = sorted(file.name for file in here.glob("state*")) + sorted(file.name for file in (here / "opt").iterdir())
            assert left == ["opentracker-public", "opentracker-public.old", "ot-dashboard", "ot-dashboard.old"], left

            # New versions that are no good: not for this machine, one that dies, and one that forgets
            good = installed.read_bytes()
            bad = here / "bad"
            bad.write_bytes(struct.pack("16s", b"\x7fELF") + b"\0" * 99)
            bad.chmod(0o755)
            assert "does not run on this machine" in run(bad, works=False)
            for script in ("exit 1", f"rm {state}; exec {ROOT}/opentracker-public $*"):
                bad.write_text(f"#!/bin/sh\n[ $1 = -v ] && echo version && exit\n{script}\n")
                assert "FAILED. The old version is running again and knows 40 peers" in run(bad, works=False)
                assert (peers(), installed.read_bytes() == good, list(here.glob("state*"))) == (40, True, []), (script, peers(), list(here.glob("state*")), (here / "neotracker.log").read_text())
            # The connection is lost, twice, while the old one stops or the new one starts, and what is left of an
            # earlier attempt is not mistaken for the state
            for verb in ("stop", "start"):
                (here / f"slow-{verb}").touch()
                (here / "state.keep").write_text("old")
                command = [sys.executable, ROOT / "tools/ot-update", ROOT / "opentracker-public", "-s", source, "--watch", "0.5"]
                update = subprocess.Popen(command, env=environment, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
                update.stdout.readline()
                update.stdout.close()
                time.sleep(0.6)
                update.send_signal(signal.SIGHUP)
                time.sleep(0.2)
                update.send_signal(signal.SIGTERM)
                assert update.wait(timeout=20) == 1
                (here / f"slow-{verb}").unlink()
                assert (peers(), list(here.glob("state*"))) == (40, []), verb
            began = time.monotonic()
            bad.write_text("#!/bin/sh\n[ $1 = -v ] && echo version && exit\nexit 1\n")
            assert "does not keep running" in run(bad, "--timeout", "60", works=False) and time.monotonic() - began < 10

            bad.write_text("#!/bin/sh\necho usage\nexit 1\n")
            assert "FAILED. The old version is running again" in run("--dashboard", bad, works=False)
            wait_for(Tracker, api)
            service("stop", "neotracker-dashboard")
            unit = (here / "neotracker-dashboard").read_text()
            (here / "neotracker-dashboard").write_text(unit + " -unheard-of")
            assert "DOES NOT RUN either" in run("--dashboard", bad, works=False)
            (here / "neotracker-dashboard").write_text(unit)
            later = json.loads((here / "charts").read_text())["Points"]
            assert later[:len(charts)] == charts and len(later) > len(charts), (charts, later)
        finally:
            for unit in ("neotracker-dashboard", "neotracker"):
                service("stop", unit)
    print("ot-update OK")


if __name__ == "__main__":
    main()
