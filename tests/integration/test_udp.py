"""The UDP tracker protocol, BEP 15.

The HTTP tests cover the torrent store; these cover the packet handling in
front of it, which has its own framing, its own connection id and its own
rules about what to answer and what to ignore.
"""

import os
import socket
import struct
import sys
import unittest

from harness import Tracker, TrackerTestCase

MAGIC = 0x41727101980


class UdpProtocol(TrackerTestCase):
    def test_connect_echoes_the_transaction_id(self):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        sock.settimeout(5)
        try:
            sock.sendto(struct.pack(">QII", MAGIC, 0, 0xDEADBEEF), ("127.0.0.1", self.tracker.port))
            action, transaction, connection_id = struct.unpack(">IIQ", sock.recv(2048)[:16])
            self.assertEqual(action, 0)
            self.assertEqual(transaction, 0xDEADBEEF)
            self.assertNotEqual(connection_id, 0)
        finally:
            sock.close()

    def test_the_connection_id_is_stable_for_one_peer(self):
        first, id_one = self.tracker.udp_connect()
        second, id_two = self.tracker.udp_connect()
        try:
            self.assertEqual(id_one, id_two)
        finally:
            first.close()
            second.close()

    def test_a_wrong_connection_id_is_refused(self):
        payload = struct.pack(">QII20s20sQQQIIIiH", 0, 1, 2, self.hash_for("udpbad"), b"p" * 20, 0, 0, 0, 0, 0, 0, -1, 6881)
        answer = self.tracker.udp_raw(payload)
        self.assertIsNotNone(answer, "expected an error packet")
        action, transaction = struct.unpack(">II", answer[:8])
        self.assertEqual(action, 3, "action 3 is the error packet")
        self.assertIn(b"Connection ID missmatch", answer[8:])

    def test_a_wrong_connection_id_is_not_answered_with_more_than_was_sent(self):
        """The sender's address is unverified at this point, so the error
        must not be a way to throw bytes at somebody else."""
        scrape = struct.pack(">QII", 0, 2, 3) + self.hash_for("udpbadscrape")
        answer = self.tracker.udp_raw(scrape)
        self.assertIsNotNone(answer, "a whole scrape is long enough to be told")
        self.assertLessEqual(len(answer), len(scrape))
        self.assertIsNone(self.tracker.udp_raw(scrape[:16]))
        self.assertIsNone(self.tracker.udp_raw(scrape[: len(answer) - 1]))
        self.assertIsNotNone(self.tracker.udp_raw(scrape[: len(answer)]))

    def test_a_packet_shorter_than_the_header_is_ignored(self):
        self.assertIsNone(self.tracker.udp_raw(b"\x00" * 15))

    def test_an_unknown_action_is_ignored(self):
        self.assertIsNone(self.tracker.udp_raw(struct.pack(">QII", MAGIC, 9, 1)))

    def test_connect_requires_the_protocol_magic(self):
        self.assertIsNone(self.tracker.udp_raw(struct.pack(">QII", MAGIC + 1, 0, 1)))

    def test_an_announce_cut_short_is_ignored(self):
        sock, connection_id = self.tracker.udp_connect()
        try:
            self.assertIsNone(self.tracker.udp_raw(struct.pack(">QII", connection_id, 1, 1) + b"\0" * 40))
        finally:
            sock.close()


class UdpAnnounce(TrackerTestCase):
    def test_a_seeder_is_counted_as_a_seeder(self):
        sock, connection_id = self.tracker.udp_connect()
        try:
            answer = self.tracker.udp_announce(sock, connection_id, self.hash_for("udpseed"), left=0)
            self.assertEqual(answer["seeders"], 1)
            self.assertEqual(answer["leechers"], 0)
            self.assertGreater(answer["interval"], 0)
        finally:
            sock.close()

    def test_a_leecher_is_counted_as_a_leecher(self):
        sock, connection_id = self.tracker.udp_connect()
        try:
            answer = self.tracker.udp_announce(sock, connection_id, self.hash_for("udpleech"), left=1024)
            self.assertEqual(answer["seeders"], 0)
            self.assertEqual(answer["leechers"], 1)
        finally:
            sock.close()

    def test_stopped_removes_the_peer(self):
        info_hash = self.hash_for("udpstop")
        sock, connection_id = self.tracker.udp_connect()
        try:
            self.tracker.udp_announce(sock, connection_id, info_hash, left=0)
            self.tracker.udp_announce(sock, connection_id, info_hash, left=0, event=3)
            answer = self.tracker.udp_announce(sock, connection_id, info_hash, left=1024)
            self.assertEqual(answer["seeders"], 0, "the seeder announced stopped")
        finally:
            sock.close()

    def test_an_announce_over_udp_is_visible_over_http(self):
        """One torrent store behind both bearers, not two."""
        info_hash = self.hash_for("udpcross")
        sock, connection_id = self.tracker.udp_connect()
        try:
            self.tracker.udp_announce(sock, connection_id, info_hash, left=0)
        finally:
            sock.close()
        scrape = self.tracker.scrape(info_hash)
        self.assertEqual(scrape[b"files"][info_hash][b"complete"], 1)

    def test_the_peer_list_carries_the_others(self):
        info_hash = self.hash_for("udppeers")
        sock, connection_id = self.tracker.udp_connect()
        try:
            answer = self.tracker.udp_announce(sock, connection_id, info_hash, left=1, port=6881)
            self.assertEqual(answer["peers"], b"", "it is alone")
            answer = self.tracker.udp_announce(sock, connection_id, info_hash, left=0, port=6882, numwant=1)
            self.assertEqual(answer["peers"], socket.inet_aton("127.0.0.1") + struct.pack(">H", 6881))
            answer = self.tracker.udp_announce(sock, connection_id, info_hash, left=0, port=6883)
            self.assertEqual(answer["peers"], socket.inet_aton("127.0.0.1") + struct.pack(">H", 6881), "no seeders for a seeder")
        finally:
            sock.close()


class UdpScrape(TrackerTestCase):
    def test_scrape_reports_the_swarm(self):
        info_hash = self.hash_for("udpscrape")
        sock, connection_id = self.tracker.udp_connect()
        try:
            self.tracker.udp_announce(sock, connection_id, info_hash, left=0)
            seeders, completed, leechers = self.tracker.udp_scrape(sock, connection_id, [info_hash])[0]
            self.assertEqual(seeders, 1)
            self.assertEqual(leechers, 0)
            self.assertEqual(completed, 0)
        finally:
            sock.close()

    def test_an_unknown_hash_scrapes_as_empty(self):
        sock, connection_id = self.tracker.udp_connect()
        try:
            self.assertEqual(self.tracker.udp_scrape(sock, connection_id, [self.hash_for("udpnone")])[0], (0, 0, 0))
        finally:
            sock.close()

    def test_several_hashes_answer_in_order(self):
        seeding = self.hash_for("udpmultiA")
        leeching = self.hash_for("udpmultiB")
        sock, connection_id = self.tracker.udp_connect()
        try:
            self.tracker.udp_announce(sock, connection_id, seeding, left=0)
            self.tracker.udp_announce(sock, connection_id, leeching, left=1024)
            answers = self.tracker.udp_scrape(sock, connection_id, [seeding, leeching])
            self.assertEqual(answers[0][0], 1, "first hash is the seeded one")
            self.assertEqual(answers[1][2], 1, "second hash is the leeched one")
        finally:
            sock.close()

    def test_a_hash_cut_short_is_not_scraped(self):
        """What follows the last whole hash is not a hash, and the bytes that
        would complete it are not the client's."""
        info_hash = self.hash_for("udpcut")
        sock, connection_id = self.tracker.udp_connect()
        try:
            sock.sendto(
                struct.pack(">QII", connection_id, 2, 3) + info_hash + b"\x00" * 7, ("127.0.0.1", self.tracker.port)
            )
            self.assertEqual(len(sock.recv(2048)), 8 + 12)
        finally:
            sock.close()

    def test_a_scrape_answers_no_more_hashes_than_the_protocol_allows(self):
        sock, connection_id = self.tracker.udp_connect()
        try:
            hashes = b"".join(self.hash_for("udpmany%d" % n) for n in range(80))
            sock.sendto(struct.pack(">QII", connection_id, 2, 4) + hashes, ("127.0.0.1", self.tracker.port))
            self.assertEqual(len(sock.recv(2048)), 8 + 12 * 74)
        finally:
            sock.close()


class UdpWorkersConfiguredAfterTheListener(TrackerTestCase):
    """The harness writes its listen lines first, so this directive lands
    below them: the position a config file should not care about."""

    config = "listen.udp.workers 4\n"

    def test_the_tracker_starts_and_still_answers_udp(self):
        sock, connection_id = self.tracker.udp_connect()
        try:
            answer = self.tracker.udp_announce(sock, connection_id, self.hash_for("udpworkers"), left=0)
            self.assertEqual(answer["seeders"], 1)
        finally:
            sock.close()


class UdpGathering(TrackerTestCase):
    config = "listen.udp.gather 1000\n"

    def test_every_request_is_answered(self):
        """Enough of them, and in small enough portions, for it to set in."""
        sock, connection_id = self.tracker.udp_connect()
        try:
            for _ in range(200):
                for i in range(8):
                    request = struct.pack(">QII", connection_id, 2, i) + self.hash_for("gather")
                    sock.sendto(request, ("127.0.0.1", self.tracker.port))
                self.assertEqual({struct.unpack(">II", sock.recv(2048)[:8]) for _ in range(8)}, {(2, i) for i in range(8)})
        finally:
            sock.close()
        self.assertNotIn("Unhandled line", self.tracker.output())


@unittest.skipUnless(sys.platform == "linux" and os.geteuid() == 0, "needs Linux and root")
class WorkersOfATrackerStartedAsRoot(TrackerTestCase):
    """Linux spreads requests only among sockets of one user. Those bound
    after the privileges were dropped got nothing to do."""

    config = "listen.udp.workers 4\nlisten.tcp.workers 4\n"

    def owners(self, protocol, state):
        with open("/proc/net/" + protocol) as table:
            rows = [line.split() for line in table]
        return [row[7] for row in rows if row[1].endswith(":%04X" % self.tracker.port) and row[3] == state]

    def test_all_sockets_belong_to_the_same_user(self):
        self.assertEqual(self.owners("udp6", "07"), ["0"] * 4)
        self.assertEqual(self.owners("tcp6", "0A"), ["0"] * 4)
        self.assertNotIn("could not bind", self.tracker.output())


class UdpAddressAlreadyTaken(TrackerTestCase):
    def test_a_second_tracker_on_the_same_udp_address_says_so(self):
        """Linux lets it start all the same, and from then on the two take
        each other's packets. FreeBSD refuses the bind that follows, and the
        warning is then what explains the refusal."""
        try:
            second = Tracker("listen.udp 127.0.0.1:%d\n" % self.tracker.port)
        except AssertionError as refused:
            said = str(refused)
        else:
            said = second.output()
            second.stop()
            second._cleanup()
        self.assertIn("is already in use", said)
        self.assertNotIn("is already in use", self.tracker.output())


if __name__ == "__main__":
    unittest.main()
