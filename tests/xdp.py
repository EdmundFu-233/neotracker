"""Requests taken from the network driver, listen.udp ... xdp=INTERFACE.

    make CPPFLAGS=-DWANT_XDP opentracker.debug
    sudo python3 tests/xdp.py

Linux only and as root, because it creates two network namespaces with a cable
between them. The tracker gets one end and this script the other, so nothing
outside of the two is touched. Needs ip and ethtool.
"""

import json
import os
import re
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.request

TRACKER = os.path.abspath(os.environ.get("OPENTRACKER", os.path.join(os.path.dirname(__file__), "..", "opentracker.debug")))
SERVER, CLIENT = "ot-xdp-server", "ot-xdp-client"
V4, V4_OTHER, V6, PORT = "10.77.0.1", "10.77.0.2", "fd77::1", 6969
QUEUES = 2
MAGIC = 0x41727101980
CLONE_NEWNET = 0x40000000


def run(*command, check=True):
    return subprocess.run(command, check=check, capture_output=True, text=True).stdout


def server(*command, **kwargs):
    return run("ip", "netns", "exec", SERVER, *command, **kwargs)


def network_down():
    for name in SERVER, CLIENT:
        run("ip", "netns", "del", name, check=False)


def network_up():
    network_down()
    for name in SERVER, CLIENT:
        run("ip", "netns", "add", name)
    queues = ["numrxqueues", str(QUEUES), "numtxqueues", str(QUEUES)]
    run("ip", "link", "add", "ot0", *queues, "netns", SERVER, "type", "veth", "peer", "name", "ot1", *queues, "netns", CLIENT)
    for name, link, addresses in (SERVER, "ot0", [V4, V4_OTHER, V6]), (CLIENT, "ot1", ["10.77.0.9", "10.77.0.10", "fd77::9"]):
        # Containers have it off
        run("ip", "netns", "exec", name, "sh", "-c", "echo 0 > /proc/sys/net/ipv6/conf/all/disable_ipv6")
        for address in addresses:
            size = "64" if ":" in address else "24"
            run("ip", "-n", name, "addr", "add", "%s/%s" % (address, size), "dev", link, *(["nodad"] if ":" in address else []))
        run("ip", "-n", name, "link", "set", "lo", "up")
        run("ip", "-n", name, "link", "set", link, "up")
        # A virtual cable leaves out checksums, a real one does not
        run("ip", "netns", "exec", name, "ethtool", "-K", link, "tx", "off")


class Tracker:
    def __init__(self, listen):
        self.dir = tempfile.mkdtemp(prefix="ot-xdp-")
        os.chmod(self.dir, 0o755)
        config = os.path.join(self.dir, "conf")
        with open(config, "w") as handle:
            handle.write("listen.tcp [::]:%d\n%s\n" % (PORT, listen))
        self.log = open(os.path.join(self.dir, "log"), "w+")
        # The leak detector needs /proc, which is gone after chroot
        self.process = subprocess.Popen(["ip", "netns", "exec", SERVER, TRACKER, "-f", config, "-d", self.dir], stdout=self.log, stderr=self.log,
                                        env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
        for _ in range(200):
            try:
                # The port is open before the workers are there, answers are not
                self.stats()
                return
            except OSError:
                if self.process.poll() is not None:
                    break
                time.sleep(0.05)
        raise AssertionError("the tracker did not start:\n" + self.output())

    def output(self):
        self.log.flush()
        with open(self.log.name) as handle:
            return handle.read()

    def stats(self):
        return urllib.request.urlopen("http://%s:%d/stats?mode=everything" % (V4, PORT), timeout=5).read().decode()

    def figure(self, name):
        found = re.search(r"<xdp>.*?<%s>(\d+)</%s>.*?</xdp>" % (name, name), self.stats(), re.S)
        return int(found[1]) if found else None

    def stop(self, how=signal.SIGTERM):
        if self.process.poll() is None:
            self.process.send_signal(how)
        code = self.process.wait(timeout=20)
        self.log.close()
        return code


def kernel_datagrams():
    """How many the udp sockets of the server were given"""
    names, values = [line.split() for line in server("cat", "/proc/net/snmp").splitlines() if line.startswith("Udp:")]
    v4 = int(values[names.index("InDatagrams")])
    v6 = re.search(r"Udp6InDatagrams\s+(\d+)", server("cat", "/proc/net/snmp6"))
    return v4 + int(v6[1])


def attached():
    return "xdp" in json.loads(server("ip", "-j", "link", "show", "ot0"))[0]


class Client:
    def __init__(self, server_ip=V4, source=None):
        self.sock = socket.socket(socket.AF_INET6 if ":" in server_ip else socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.settimeout(2)
        if source:
            self.sock.bind((source, 0))
        self.sock.connect((server_ip, PORT))
        answer = self.ask(struct.pack(">QII", MAGIC, 0, 0xDEADBEEF))
        assert answer[:8] == struct.pack(">II", 0, 0xDEADBEEF), answer
        self.connection_id = answer[8:16]

    def ask(self, packet):
        self.sock.send(packet)
        return self.sock.recv(4096)

    def announce_packet(self, info_hash, port, left=1000, transaction=1, numwant=200):
        return self.connection_id + struct.pack(">II20s20sQQQIIIiH", 1, transaction, info_hash, b"-XX0001-abcdefghijkl", 0, left, 0, 0, 0, 1, numwant, port)

    def announce(self, info_hash, port, left=1000):
        answer = self.ask(self.announce_packet(info_hash, port, left))
        action, _, _, leechers, seeders = struct.unpack(">IIIII", answer[:20])
        assert action == 1, answer
        return leechers, seeders, answer[20:]

    def scrape(self, *hashes):
        answer = self.ask(self.connection_id + struct.pack(">II", 2, 7) + b"".join(hashes))
        assert answer[:8] == struct.pack(">II", 2, 7), answer
        return [struct.unpack(">III", answer[i : i + 12]) for i in range(8, len(answer), 12)]

    def close(self):
        self.sock.close()


class XdpCase(unittest.TestCase):
    listen = "listen.udp [::]:%d xdp=ot0" % PORT

    def setUp(self):
        self.tracker = Tracker(self.listen)

    def tearDown(self):
        self.assertEqual(self.tracker.stop(), 0)
        with open(self.tracker.log.name) as handle:
            log = handle.read()
        self.assertNotIn("Sanitizer", log, log)
        self.assertNotIn("runtime error", log, log)

    def client(self, *args):
        client = Client(*args)
        self.addCleanup(client.close)
        return client

    def assertTaken(self, before, count=0):
        """Nothing since then has gone through the kernel, except for this"""
        self.assertEqual(kernel_datagrams() - before, count)


class Both(XdpCase):
    def test_it_is_in_use(self):
        self.assertIn("by xdp: %d queues, native" % QUEUES, self.tracker.output())
        self.assertTrue(attached())
        self.assertEqual(self.tracker.figure("queues"), QUEUES)
        self.assertEqual(self.tracker.figure("native"), QUEUES)

    def test_two_peers_find_each_other(self):
        for ip, one, two, address in (V4, "10.77.0.9", "10.77.0.10", socket.inet_aton("10.77.0.9")), (V6, "fd77::9", "fd77::9", socket.inet_pton(socket.AF_INET6, "fd77::9")):
            with self.subTest(ip):
                before, info_hash = kernel_datagrams(), os.urandom(20)
                self.assertEqual(self.client(ip, one).announce(info_hash, 5001, left=0)[2], b"")
                leechers, seeders, peers = self.client(ip, two).announce(info_hash, 5002)
                self.assertEqual(peers, address + struct.pack(">H", 5001))
                self.assertEqual((seeders, leechers), (1, 0) if (seeders, leechers) == (1, 0) else (1, 1))
                self.assertEqual(self.client(ip).scrape(info_hash, os.urandom(20)), [(1, 0, 1), (0, 0, 0)])
                self.assertTaken(before)

    def test_answers_are_those_of_the_kernel_path(self):
        """Loopback is not what the program is attached to"""
        code = ("import socket,sys;s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);s.settimeout(2);"
                "s.connect(('127.0.0.1',%d));s.send(bytes.fromhex('%s'));c=s.recv(99)[8:16];"
                "s.send(c+bytes.fromhex(sys.argv[1]));print(s.recv(4096).hex())" % (PORT, struct.pack(">QII", MAGIC, 0, 1).hex()))
        info_hash, client = os.urandom(20), self.client()
        for port in range(1000, 1150):
            client.announce(info_hash, port)
        for what in struct.pack(">II", 2, 7) + info_hash, struct.pack(">II", 1, 9) + info_hash + bytes(72) + struct.pack(">iH", 0, 77):
            before = kernel_datagrams()
            ours = client.ask(client.connection_id + what)
            self.assertTaken(before)
            theirs = bytes.fromhex(server(sys.executable, "-c", code, what.hex()).strip())
            if what[3] == 1:  # an interval is random, and the second one to ask finds one peer more
                ours, theirs = ours[:8], theirs[:8]
            self.assertEqual(ours, theirs)

    def test_a_full_answer(self):
        info_hash, client = os.urandom(20), self.client()
        for port in range(1000, 1300):
            client.announce(info_hash, port)
        self.assertEqual(len(client.announce(info_hash, 900)[2]), 200 * 6)

    def test_the_longest_scrape(self):
        client, before = self.client(), kernel_datagrams()
        self.assertEqual(len(client.scrape(*[os.urandom(20) for _ in range(72)])), 72)
        self.assertTaken(before)

    def test_every_length(self):
        """Odd ones too, the checksum has to be right for all of them. Those
        that are too short for a request must not be answered."""
        client = self.client()
        for size in list(range(0, 120)) + [1451, 1452, 1453]:
            client.sock.send((client.connection_id + struct.pack(">II", 2, size) + os.urandom(1500))[:size])
        answered = {struct.unpack(">II", client.sock.recv(4096)[:8])[1] for _ in range(107)}
        self.assertEqual(answered, set(range(16, 120)) | {1451, 1452, 1453})
        self.assertEqual(self.tracker.figure("malformed"), 0)

    def test_a_wrong_connection_id(self):
        client = self.client()
        client.connection_id = bytes(8)
        self.assertIn(b"Connection ID missmatch", client.ask(client.announce_packet(os.urandom(20), 5)))

    def test_fragments_are_left_to_the_kernel(self):
        # Not the interface, that would switch off IPv6
        route = ["ip", "-n", CLIENT, "route", "change", "10.77.0.0/24", "dev", "ot1", "src", "10.77.0.9"]
        run(*route, "mtu", "900")
        try:
            client, before = self.client(), kernel_datagrams()
            self.assertEqual(len(client.scrape(*[os.urandom(20) for _ in range(60)])), 60)
            self.assertTaken(before, 1)
        finally:
            run(*route)

    def test_a_broken_packet_is_not_answered(self):
        client = self.client()
        request = client.announce_packet(os.urandom(20), 5)
        raw = socket.socket(socket.AF_INET, socket.SOCK_RAW, socket.IPPROTO_UDP)
        raw.settimeout(0.5)
        self.addCleanup(raw.close)
        ours = client.sock.getsockname()[1]
        client.sock.settimeout(0.3)
        for header in (ours, PORT, 8 + len(request), 0x1234), (ours, PORT, 2000, 0), (ours, PORT, 3, 0):
            raw.sendto(struct.pack(">HHHH", *header) + request, (V4, 0))
            self.assertRaises(TimeoutError, client.sock.recv, 4096)
        self.assertEqual(self.tracker.figure("malformed"), 3)
        # Without a checksum, and with something behind the end of the datagram
        client.sock.settimeout(2)
        raw.sendto(struct.pack(">HHHH", ours, PORT, 8 + len(request), 0) + request + b"padding", (V4, 0))
        self.assertEqual(client.sock.recv(4096)[:4], struct.pack(">I", 1))

    def test_nothing_is_lost_or_mixed_up_under_load(self):
        """Many more than there are frames, from clients on every queue"""
        clients = [self.client(ip) for ip in (V4, V6) * 8]
        before, info_hashes, total = kernel_datagrams(), [os.urandom(20) for _ in range(500)], 0
        for round_ in range(150):
            for index, client in enumerate(clients):
                for i in range(16):
                    client.sock.send(client.announce_packet(info_hashes[(round_ + i * 7) % 500], 1000 + index, transaction=round_ << 8 | i))
            for client in clients:
                got = {struct.unpack(">II", client.sock.recv(4096)[:8]) for _ in range(16)}
                self.assertEqual(got, {(1, round_ << 8 | i) for i in range(16)})
                total += 16
        self.assertGreater(total, 4 * 4096)
        self.assertTaken(before)
        self.assertEqual(self.tracker.figure("dropped"), 0)

    def test_other_ports_and_tcp_are_not_touched(self):
        echo = subprocess.Popen(["ip", "netns", "exec", SERVER, sys.executable, "-c",
                                 "import socket;s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM);s.bind(('',7000));"
                                 "print(flush=True);d,a=s.recvfrom(99);s.sendto(d,a)"], stdout=subprocess.PIPE)
        echo.stdout.readline()
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.settimeout(2)
            sock.sendto(b"hello", (V4, 7000))
            self.assertEqual(sock.recv(99), b"hello")
        echo.wait()
        echo.stdout.close()
        self.assertIn("<peers>", self.tracker.stats())

    def test_the_program_is_gone_after_kill(self):
        self.assertTrue(attached())
        # The process that ip became is the tracker
        self.assertEqual(self.tracker.stop(signal.SIGKILL), -signal.SIGKILL)
        for _ in range(50):
            if not attached():
                break
            time.sleep(0.02)
        self.assertFalse(attached())
        self.tracker = Tracker("listen.udp [::]:%d" % PORT)
        before = kernel_datagrams()
        self.client()
        self.assertTaken(before, 1)
        self.tracker.stop()
        self.tracker = Tracker(self.listen)
        self.assertTrue(attached())

    def test_a_second_tracker_takes_the_usual_way(self):
        with open(os.path.join(self.tracker.dir, "second"), "w") as handle:
            handle.write("listen.udp [::]:6970 xdp=ot0\n")
        with open(os.path.join(self.tracker.dir, "second.log"), "w+") as log:
            second = subprocess.Popen(["ip", "netns", "exec", SERVER, TRACKER, "-f", handle.name, "-d", self.tracker.dir], stdout=log, stderr=log,
                                      env=dict(os.environ, ASAN_OPTIONS="detect_leaks=0"))
            time.sleep(1.5)
            second.terminate()
            self.assertEqual(second.wait(timeout=20), 0)
            log.seek(0)
            self.assertIn("no xdp on ot0", log.read())
        before = kernel_datagrams()
        self.client()
        self.assertTaken(before)


class OneAddress(XdpCase):
    listen = "listen.udp %s:%d xdp=ot0\nlisten.udp %s:%d" % (V4, PORT, V4_OTHER, PORT)

    def test_only_that_address_is_taken(self):
        before = kernel_datagrams()
        self.client(V4)
        self.assertTaken(before)
        self.client(V4_OTHER)
        self.assertTaken(before, 1)


class OneAddress6(XdpCase):
    listen = "listen.udp [%s]:%d xdp=ot0\nlisten.udp %s:%d" % (V6, PORT, V4, PORT)

    def test_only_that_address_is_taken(self):
        before = kernel_datagrams()
        self.client(V6)
        self.assertTaken(before)
        self.client(V4)
        self.assertTaken(before, 1)


class AnyV4(XdpCase):
    listen = "listen.udp 0.0.0.0:%d xdp=ot0" % PORT

    def test_any_address(self):
        before = kernel_datagrams()
        self.client(V4)
        self.client(V4_OTHER)
        self.assertTaken(before)


class NoInterface(XdpCase):
    listen = "listen.udp [::]:%d xdp=nosuch0" % PORT

    def test_requests_take_the_usual_way(self):
        self.assertIn("no xdp on nosuch0", self.tracker.output())
        self.assertIsNone(self.tracker.figure("queues"))
        before = kernel_datagrams()
        self.client()
        self.assertTaken(before, 1)


if __name__ == "__main__":
    if not sys.platform.startswith("linux") or os.geteuid():
        sys.exit("Linux and root only")
    import ctypes

    network_up()
    try:
        # Be the client from here on
        with open("/run/netns/" + CLIENT) as handle:
            if ctypes.CDLL(None, use_errno=True).setns(handle.fileno(), CLONE_NEWNET):
                raise OSError(ctypes.get_errno(), "setns")
        result = unittest.main(exit=False).result
    finally:
        network_down()
    sys.exit(not result.wasSuccessful())
