"""The state file: a tracker that is stopped and started again goes on as if
nothing had happened, and does not trust a file that is not its own."""

import os
import random
import re
import signal
import struct
import subprocess
import time

from harness import TRACKER, TrackerTestCase


def number(tracker, name):
    return int(re.search(rb"<%s>(\d+)</%s>" % (name, name), tracker.stats("everything")).group(1))


class State(TrackerTestCase):
    config = "tracker.state_file {dir}/state\n"

    def path(self):
        return os.path.join(self.tracker.dir, "state")

    def halt(self, how=signal.SIGINT):
        self.tracker.torrent_count()  # behind the connections of the test
        self.tracker.process.send_signal(how)
        self.assertEqual(self.tracker.process.wait(timeout=20), 0, self.tracker.output())

    def resume(self):
        environment = dict(os.environ, ASAN_OPTIONS="abort_on_error=0")
        self.tracker.process = subprocess.Popen([TRACKER, "-f", self.tracker.config], stdout=self.tracker.log, stderr=self.tracker.log, env=environment)
        self.tracker._wait_for_port()

    def everybody(self, info_hash, count):
        """The peers of both families, with what they were counted as"""
        answer = self.tracker.announce(info_hash, port=1, left=1, ip="203.0.113.1", numwant=200, event="stopped")
        scraped = self.tracker.scrape(info_hash)[b"files"][info_hash]
        answer = self.tracker.announce(info_hash, port=1, left=1, ip="203.0.113.1", numwant=200)
        self.tracker.announce(info_hash, port=1, left=1, ip="203.0.113.1", event="stopped")
        peers4, peers6 = answer.get(b"peers", b""), answer.get(b"peers6", b"")
        return (scraped, {peers4[i : i + 6] for i in range(0, len(peers4), 6)}, {peers6[i : i + 18] for i in range(0, len(peers6), 18)})

    def test_everything_is_there_after_a_restart(self):
        few, seeds, many = self.hash_for("few"), self.hash_for("seeds"), self.hash_for("many")
        for i in range(5):
            self.tracker.announce(few, port=1000 + i, left=i % 2, ip="198.51.100.%d" % (9 - i))
            self.tracker.announce(few, port=1000 + i, left=i % 2, ip="2001:db8::%x" % (9 - i))
        self.tracker.announce(seeds, port=7, left=0, ip="198.51.100.1", event="completed")
        self.tracker.announce(seeds, port=7, left=0, ip="198.51.100.1", event="stopped")
        # Enough for each kind of bucket list, in either family
        sock, connection_id = self.tracker.udp_connect()
        for i in range(700):
            self.tracker.udp_announce(sock, connection_id, many, left=i % 3, port=2000 + i)
        for i in range(600):
            self.tracker.announce(self.hash_for("many6"), port=2000 + i, left=i % 3, ip="2001:db8::%x:1" % random.Random(i).randrange(65536))

        before = [self.everybody(few, 10), self.tracker.scrape(seeds), self.tracker.scrape(many), self.tracker.scrape(self.hash_for("many6"))]
        self.assertEqual((len(before[0][1]), len(before[0][2])), (5, 5))
        self.assertEqual(before[1][b"files"][seeds], {b"complete": 0, b"downloaded": 1, b"incomplete": 0})
        self.assertEqual(before[2][b"files"][many][b"incomplete"] + before[2][b"files"][many][b"complete"], 700)
        self.assertEqual(number(self.tracker, b"state_kept"), 1)
        announces = [int(n) for n in re.findall(rb"<announce>(\d+)</announce>", self.tracker.stats("everything"))]

        time.sleep(1.1)
        self.halt()
        self.assertEqual(os.stat(self.path()).st_mode & 0o777, 0o600)
        self.assertNotIn("state.new", os.listdir(self.tracker.dir))
        self.resume()
        self.assertFalse(os.path.exists(self.path()), "left behind with everybody's address")

        self.assertEqual([int(n) for n in re.findall(rb"<announce>(\d+)</announce>", self.tracker.stats("everything"))], announces)
        process = number(self.tracker, b"seconds")
        self.assertLess(process, number(self.tracker, b"uptime"), "began to count anew")
        self.assertEqual([self.everybody(few, 10), self.tracker.scrape(seeds), self.tracker.scrape(many), self.tracker.scrape(self.hash_for("many6"))], before)
        self.assertEqual(self.tracker.torrent_count(), 4)

        # The same connection id is good, and nobody is there twice
        for i in range(700):
            self.tracker.udp_announce(sock, connection_id, many, left=i % 3, port=2000 + i)
        sock.close()
        self.assertEqual(self.tracker.scrape(many), before[2])

        # Once more, by the signal that service managers send
        self.halt(signal.SIGTERM)
        self.resume()
        self.assertEqual(self.tracker.scrape(many), before[2])

    def test_it_stops_if_started_by_nohup(self):
        self.halt()
        before = signal.signal(signal.SIGHUP, signal.SIG_IGN)
        try:
            self.resume()
        finally:
            signal.signal(signal.SIGHUP, before)
        self.halt()

    def test_a_second_signal_does_not_interrupt_saving(self):
        sock, connection_id = self.tracker.udp_connect()
        for i in range(20000):
            self.tracker.udp_announce(sock, connection_id, self.hash_for("signal%d" % i), left=1, port=2000)
        sock.close()
        self.tracker.process.send_signal(signal.SIGTERM)
        for _ in range(200):
            if self.tracker.process.poll() is not None:
                break
            self.tracker.process.send_signal(signal.SIGTERM)
            time.sleep(0.001)
        self.assertEqual(self.tracker.process.wait(timeout=20), 0, self.tracker.output())
        self.assertNotIn("state.new", os.listdir(self.tracker.dir))
        self.resume()
        self.assertEqual(self.tracker.torrent_count(), 20000)

    def test_a_file_that_is_damaged_is_left_alone(self):
        info_hash = self.hash_for("damaged")
        for port in range(1, 8):
            self.tracker.announce(info_hash, port=port, left=1, ip="2001:db8::%x" % port)
        self.halt()
        with open(self.path(), "rb") as handle:
            good = handle.read()
        other = random.Random(1)
        damaged = [b"", b"x", good[:-8], good[: len(good) // 16 * 8], good + b"\0" * 8, b"\0" * len(good), b"\xff" * 256]
        for _ in range(6):
            at = other.randrange(len(good))
            damaged.append(good[:at] + bytes([good[at] ^ 1 << other.randrange(8)]) + good[at + 1 :])
        for content in damaged:
            with open(self.path(), "wb") as handle:
                handle.write(content)
            self.resume()
            self.assertEqual(self.tracker.torrent_count(), 0)
            self.assertTrue(os.path.exists(self.path()))
            self.tracker.process.kill()
            self.tracker.process.wait()
        with open(self.path(), "wb") as handle:
            handle.write(good)
        self.resume()
        self.assertEqual(self.tracker.scrape(info_hash)[b"files"][info_hash][b"incomplete"], 7)

    def rewind(self, minutes):
        """As if the file had been written that long ago"""
        with open(self.path(), "rb") as handle:
            content = bytearray(handle.read()[:-8])
        saved_at = struct.unpack_from("=q", content, 8)[0]
        struct.pack_into("=q", content, 8, saved_at - 60 * minutes)
        total, mask = 0, 2**64 - 1
        for (word,) in struct.iter_unpack("=Q", content):
            total = (total ^ word) * 0x9E3779B97F4A7C15 & mask
            total ^= total >> 29
        with open(self.path(), "wb") as handle:
            handle.write(content + struct.pack("=Q", total ^ mask))

    def test_time_goes_on_while_the_tracker_is_down(self):
        info_hash, done = self.hash_for("old"), self.hash_for("done")
        self.tracker.announce(info_hash, port=1, left=1)
        self.tracker.announce(done, port=1, left=0, event="completed")
        for minutes, left in ((40, 1), (4, 1), (2, 0)):  # 45 is the timeout
            self.halt()
            self.rewind(minutes)
            self.resume()
            files = self.tracker.scrape(info_hash)[b"files"]
            self.assertEqual(files.get(info_hash, {}).get(b"incomplete", 0), left, minutes)
            self.assertEqual(self.tracker.scrape(done)[b"files"][done], {b"complete": left, b"downloaded": 1, b"incomplete": 0})
        self.assertEqual(self.tracker.torrent_count(), 1)

    def test_a_place_that_can_not_be_written_to_is_reported(self):
        self.halt()
        with open(self.tracker.config, "a") as handle:
            handle.write("tracker.state_file %s/missing/state\n" % self.tracker.dir)
        self.resume()
        self.assertEqual(number(self.tracker, b"state_kept"), 0)
        self.assertIn("is not going to be saved", self.tracker.output())
        self.tracker.announce(self.hash_for("lost"), port=1, left=1)
        self.halt()
        self.assertIn("Could not save the state", self.tracker.output())
        self.resume()


class BlockedMeanwhile(TrackerTestCase):
    config = State.config + "access.blacklist {dir}/blacklist\n"
    files = {"blacklist": b""}
    halt, resume = State.halt, State.resume

    def test_a_torrent_blocked_in_between_is_not_restored(self):
        for name in ("one", "two"):
            self.tracker.announce(self.hash_for(name), port=1, left=1)
        self.halt()
        with open(os.path.join(self.tracker.dir, "blacklist"), "w") as handle:
            handle.write(self.hash_for("one").hex() + "\n")
        self.resume()
        self.assertEqual(self.tracker.torrent_count(), 1)
