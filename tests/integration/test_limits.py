"""Limits on peers and torrents, with the real binary and its config file."""

import re
import unittest

from harness import Tracker, TrackerTestCase


def figures(tracker):
    text = tracker.stats("everything").decode()
    block = re.search(r"<limits>(.*?)</limits>", text, re.S)
    return {k: int(v) for k, v in re.findall(r"<(\w+)>(\d+)</", block.group(1))} if block else None


class WithoutLimits(TrackerTestCase):
    def test_they_are_not_mentioned(self):
        self.assertIsNone(figures(self.tracker))


class PeerLimit(TrackerTestCase):
    config = "tracker.max_peers 5\ntracker.max_torrents 4\ntracker.state_file {dir}/state\n"

    def test_newcomers_are_answered_but_not_kept(self):
        info_hash = self.hash_for("limit")
        for port in range(1, 6):
            self.tracker.announce(info_hash, port=port, left=1)
        answer = self.tracker.announce(info_hash, port=6, left=1)
        self.assertEqual((answer[b"incomplete"], len(answer[b"peers"])), (5, 30))
        self.assertGreater(answer[b"interval"], 60)

        sock, connection = self.tracker.udp_connect()
        with sock:
            answer = self.tracker.udp_announce(sock, connection, info_hash, left=1, port=7)
            self.assertEqual((answer["leechers"], len(answer["peers"])), (5, 30))
            # Known, so it does not count as a newcomer, and is not sent itself
            answer = self.tracker.udp_announce(sock, connection, info_hash, left=1, port=3)
            self.assertEqual((answer["leechers"], len(answer["peers"])), (5, 24))
        self.tracker.announce(self.hash_for("other"), port=8, left=1)
        self.assertEqual(self.tracker.torrent_count(), 1)

        seen = figures(self.tracker)
        self.assertEqual((seen["peers"], seen["torrents"], seen["peers_per_ip"]), (5, 4, 0))
        self.assertEqual((seen["refused_peers"], seen["refused_torrents"], seen["refused_per_ip"]), (3, 0, 0))

        self.tracker.announce(info_hash, port=1, left=1, event="stopped")
        self.assertEqual(self.tracker.announce(info_hash, port=6, left=1)[b"incomplete"], 5)


class LimitPerAddress(TrackerTestCase):
    config = "tracker.max_peers_per_ip 3\ntracker.state_file {dir}/state\n"

    def test_it_holds_across_torrents_and_a_restart(self):
        for i in range(6):
            self.tracker.announce(self.hash_for("t%d" % i), port=7000 + i, left=0)
        self.assertEqual(self.tracker.torrent_count(), 3)
        self.assertEqual(figures(self.tracker)["refused_per_ip"], 3)

        self.tracker.process.send_signal(2)
        self.tracker.process.wait(timeout=10)
        with open(self.tracker.dir + "/state", "rb") as handle:
            state = handle.read()
        after = Tracker(self.config, files={"state": state})
        try:
            self.assertEqual(after.torrent_count(), 3)
            after.announce(self.hash_for("t0"), port=7000, left=0)
            after.announce(self.hash_for("t9"), port=7009, left=0)
            self.assertEqual(after.torrent_count(), 3, "peers from the state file were not counted")
            after.announce(self.hash_for("t0"), port=7000, left=0, event="stopped")
            self.assertEqual(after.announce(self.hash_for("t9"), port=7009, left=0)[b"complete"], 1)
            self.assertEqual(after.stop(), [])
        finally:
            after._cleanup()


if __name__ == "__main__":
    unittest.main()
