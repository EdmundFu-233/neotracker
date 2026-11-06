"""Live sync, driven over the multicast group a cluster would use.

Live sync sits behind WANT_SYNC_LIVE, so these only run against a binary
built with it: make check-livesync. Against any other build they skip, which
is what the feature list in -v is for.
"""

import socket
import struct
import subprocess
import unittest

from harness import TRACKER, Tracker, TrackerTestCase

# enum { OT_SYNC_PEER4, OT_SYNC_PEER6 } in src/ot_livesync.c
SYNC_PEER4 = 0
SYNC_PEER6 = 1

# src/trackerlogic.h
FLAG_SEEDING = 0x80
FLAG_COMPLETED = 0x40
FLAG_STOPPED = 0x20


def has_livesync():
    done = subprocess.run([TRACKER, "-v"], capture_output=True, timeout=30)
    return b"WANT_SYNC_LIVE" in done.stderr


def peer4(address, port, flags):
    """Four bytes of address, two of port, one of flags, one the tracker
    overwrites with its own idea of the time."""
    return socket.inet_aton(address) + struct.pack("!H", port) + bytes([flags, 0])


def peer6(address, port, flags):
    return socket.inet_pton(socket.AF_INET6, address) + struct.pack("!H", port) + bytes([flags, 0])


def packet(kind, entries, tracker_id=0xDEADBEEF):
    body = b"".join(info_hash + peer for info_hash, peer in entries)
    return struct.pack("!I", tracker_id) + struct.pack("!I", kind) + body


@unittest.skipUnless(has_livesync(), "this build has no WANT_SYNC_LIVE")
class LiveSyncIn(TrackerTestCase):
    config = "livesync.cluster.listen 127.0.0.1:{livesync_port}\nlivesync.cluster.node_ip 127.0.0.1\n"

    def counts(self, info_hash):
        """Seeders and leechers a scrape reports for one torrent."""
        files = self.tracker.scrape(info_hash)[b"files"]
        if info_hash not in files:
            return None
        entry = files[info_hash]
        return entry[b"complete"], entry[b"incomplete"]

    def test_a_synced_seeder_arrives(self):
        info_hash = self.hash_for("sync-seed")
        self.tracker.livesync_send(packet(SYNC_PEER4, [(info_hash, peer4("10.1.2.3", 6881, FLAG_SEEDING))]))
        self.assertTrue(self.tracker.wait_until(lambda: self.counts(info_hash) == (1, 0)),
                        "scrape says %r" % (self.counts(info_hash),))

    def test_a_synced_leecher_arrives(self):
        info_hash = self.hash_for("sync-leech")
        self.tracker.livesync_send(packet(SYNC_PEER4, [(info_hash, peer4("10.1.2.4", 6881, 0))]))
        self.assertTrue(self.tracker.wait_until(lambda: self.counts(info_hash) == (0, 1)),
                        "scrape says %r" % (self.counts(info_hash),))

    def test_a_v6_peer_arrives(self):
        info_hash = self.hash_for("sync-v6")
        self.tracker.livesync_send(packet(SYNC_PEER6, [(info_hash, peer6("2001:db8::1", 6881, FLAG_SEEDING))]))
        self.assertTrue(self.tracker.wait_until(lambda: self.counts(info_hash) == (1, 0)),
                        "scrape says %r" % (self.counts(info_hash),))

    def test_many_v6_announces_do_not_overflow_the_send_buffer(self):
        """The outgoing peer buffer is filled by announces to a clustered
        tracker. The flush watermark used sizeof(ot_peer) (== 1), so a v6
        record could be appended past the 1480-byte buffer onto the adjacent
        fill field, which then drove an oversized stack copy. Well past the
        old overflow point (~37 v6 peers) the tracker must still be alive."""
        last = None
        for i in range(80):
            last = self.tracker.announce(self.hash_for("flood-%d" % i),
                                         ip="2001:db8::%x" % (i + 1), port=7000 + i, left=1)
        self.assertIn(b"complete", last, "the tracker stopped answering mid-flood")
        # tearDown's stop() surfaces any sanitizer complaint on the way out.

    def test_one_packet_carries_several_torrents(self):
        hashes = [self.hash_for("sync-many-%d" % i) for i in range(4)]
        self.tracker.livesync_send(packet(SYNC_PEER4, [(h, peer4("10.1.2.%d" % (5 + i), 6881, FLAG_SEEDING))
                                                       for i, h in enumerate(hashes)]))
        self.assertTrue(self.tracker.wait_until(lambda: all(self.counts(h) == (1, 0) for h in hashes)))

    def test_a_stopped_peer_is_taken_away_again(self):
        info_hash = self.hash_for("sync-stop")
        peer = peer4("10.1.2.9", 6881, FLAG_SEEDING)
        self.tracker.livesync_send(packet(SYNC_PEER4, [(info_hash, peer)]))
        self.assertTrue(self.tracker.wait_until(lambda: self.counts(info_hash) == (1, 0)))

        self.tracker.livesync_send(packet(SYNC_PEER4, [(info_hash, peer4("10.1.2.9", 6881, FLAG_STOPPED))]))
        self.assertTrue(self.tracker.wait_until(lambda: self.counts(info_hash) in (None, (0, 0))),
                        "scrape still says %r" % (self.counts(info_hash),))

    def test_a_truncated_entry_is_dropped(self):
        """The loop takes whole hash and peer pairs and leaves a short tail
        where it is, so the complete entry before it still lands."""
        good, short = self.hash_for("sync-good"), self.hash_for("sync-short")
        payload = packet(SYNC_PEER4, [(good, peer4("10.1.2.10", 6881, FLAG_SEEDING))]) + short + b"\x0a\x01"
        self.tracker.livesync_send(payload)
        self.assertTrue(self.tracker.wait_until(lambda: self.counts(good) == (1, 0)))
        self.assertIsNone(self.counts(short))

    def test_an_unknown_packet_type_is_ignored(self):
        info_hash = self.hash_for("sync-unknown")
        self.tracker.livesync_send(packet(99, [(info_hash, peer4("10.1.2.11", 6881, FLAG_SEEDING))]))
        self.assertFalse(self.tracker.wait_until(lambda: self.counts(info_hash) is not None, timeout=1))

    def test_synced_peers_are_counted(self):
        """The live sync worker keeps its own tally like every other worker,
        and ?mode=syncs is the sum of them."""
        before = int(self.tracker.stats("syncs").split()[0])
        hashes = [self.hash_for("sync-count-%d" % i) for i in range(3)]
        self.tracker.livesync_send(packet(SYNC_PEER4, [(h, peer4("10.1.2.%d" % (20 + i), 6881, FLAG_SEEDING))
                                                       for i, h in enumerate(hashes)]))
        self.assertTrue(self.tracker.wait_until(
            lambda: int(self.tracker.stats("syncs").split()[0]) == before + 3),
            "syncs says %s" % self.tracker.stats("syncs").split()[0])

    def test_a_packet_with_nothing_but_a_header_is_ignored(self):
        before = self.tracker.torrent_count()
        self.tracker.livesync_send(struct.pack("!I", 0xDEADBEEF) + struct.pack("!I", SYNC_PEER4))
        self.assertFalse(self.tracker.wait_until(lambda: self.tracker.torrent_count() != before, timeout=1))


@unittest.skipUnless(has_livesync(), "this build has no WANT_SYNC_LIVE")
class LiveSyncAccess(TrackerTestCase):
    """Nothing blesses 127.0.0.1 here, so the tracker should take nothing
    from it. Source address checking is all live sync has."""

    config = "livesync.cluster.listen 127.0.0.1:{livesync_port}\nlivesync.cluster.node_ip 10.0.0.1\n"

    def test_an_unblessed_sender_is_ignored(self):
        info_hash = self.hash_for("sync-unblessed")
        self.tracker.livesync_send(packet(SYNC_PEER4, [(info_hash, peer4("10.1.2.12", 6881, FLAG_SEEDING))]))
        self.assertFalse(self.tracker.wait_until(lambda: self.tracker.torrent_count() != 0, timeout=1))


@unittest.skipUnless(has_livesync(), "this build has no WANT_SYNC_LIVE")
class LiveSyncUnconfigured(TrackerTestCase):
    """A binary that has the feature but no cluster to join. Somebody whose
    packager turned WANT_SYNC_LIVE on did not ask for live sync and should
    not be able to tell that it is there."""

    config = ""

    def test_the_tracker_runs_anyway(self):
        info_hash = self.hash_for("no-cluster")
        self.tracker.announce(info_hash, port=6881, left=0)
        self.assertEqual(self.tracker.torrent_count(), 1)

    def test_nothing_is_said_about_the_missing_cluster(self):
        self.assertNotIn("sync", self.tracker.output().lower())

    def test_no_socket_is_bound_for_it(self):
        """A configured tracker holds the wildcard address on that port, so
        taking it here proves nothing was started."""
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            sock.bind(("0.0.0.0", self.tracker.livesync_port))
        finally:
            sock.close()

    def test_announcing_stays_clean(self):
        """Enough announces to pass the watermark that would flush an
        outgoing buffer, if there were one to flush. The sanitizers in this
        build turn anything the attempt touched into a failure."""
        for i in range(200):
            self.tracker.announce(self.hash_for("no-cluster-%d" % i), port=6881 + i, left=0)
        self.assertEqual(self.tracker.torrent_count(), 200)


# RFC 2365 sets 239.192.0.0/14 aside for exactly this kind of use
OWN_GROUP = "239.192.0.7"
# A group nothing in this suite ever joins. Deliberately not the default one:
# other trackers here do join that, on ports the harness picks at random, and
# a socket bound to the wildcard address shares a port's multicast traffic
# with anything else on the host that has joined the group it is addressed
# to. Two clusters sharing a host and a port is pathological in the field but
# routine in a test suite.
UNJOINED_GROUP = "239.192.0.99"


@unittest.skipUnless(has_livesync(), "this build has no WANT_SYNC_LIVE")
class LiveSyncGroup(TrackerTestCase):
    config = ("livesync.cluster.group %s\n"
              "livesync.cluster.listen 127.0.0.1:{livesync_port}\n"
              "livesync.cluster.node_ip 127.0.0.1\n" % OWN_GROUP)

    def test_the_configured_group_is_joined(self):
        info_hash = self.hash_for("own-group")
        self.tracker.livesync_send(packet(SYNC_PEER4, [(info_hash, peer4("10.1.3.1", 6881, FLAG_SEEDING))]),
                                   group=OWN_GROUP)
        self.assertTrue(self.tracker.wait_until(lambda: self.tracker.torrent_count() == 1))

    def test_another_group_is_left_alone(self):
        """A cluster that picked its own group hears nothing from the others."""
        info_hash = self.hash_for("not-our-group")
        self.tracker.livesync_send(packet(SYNC_PEER4, [(info_hash, peer4("10.1.3.2", 6881, FLAG_SEEDING))]),
                                   group=UNJOINED_GROUP)
        self.assertFalse(self.tracker.wait_until(lambda: self.tracker.torrent_count() != 0, timeout=1))


@unittest.skipUnless(has_livesync(), "this build has no WANT_SYNC_LIVE")
class LiveSyncGroupRefused(unittest.TestCase):
    """A cluster that asked for a group of its own must not quietly end up on
    the one every other opentracker is on, so a line that does not name a
    group stops the tracker rather than falling back."""

    def start_with(self, group):
        return Tracker("livesync.cluster.group %s\n"
                       "livesync.cluster.listen 127.0.0.1:{livesync_port}\n"
                       "livesync.cluster.node_ip 127.0.0.1\n" % group)

    def test_a_unicast_address_stops_the_tracker(self):
        with self.assertRaises(AssertionError) as caught:
            self.start_with("10.0.0.1")
        self.assertIn("multicast address", str(caught.exception))

    def test_so_does_something_that_is_not_an_address(self):
        with self.assertRaises(AssertionError) as caught:
            self.start_with("not-an-address")
        self.assertIn("multicast address", str(caught.exception))

    def test_a_group_at_either_end_of_the_range_is_taken(self):
        for group in ("224.0.0.1", "239.255.255.255"):
            tracker = self.start_with(group)
            try:
                self.assertEqual(tracker.torrent_count(), 0)
            finally:
                tracker.stop()
