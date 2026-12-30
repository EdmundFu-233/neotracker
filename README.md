## neotracker - a performance-focused fork of opentracker

**neotracker** is a fork of [opentracker](https://erdgeist.org/arts/software/opentracker/), the open and free BitTorrent tracker written by
**Dirk Engling** (erdgeist). The design, the protocol implementation and most of the code are his work. This repository follows opentracker 2.x
and is meant for public trackers, from a small VPS with one core and 1 GB of memory upwards. It adds:

* **Less CPU per request.** UDP is received and answered in batches on Linux, memory is prefetched for a whole batch, torrents and peers are found faster.
* **Smaller answers.** Peers are not sent themselves, nor seeders other seeders, unless the swarm is larger than the number of peers asked for.
* **Cheap statistics.** Reading them does not walk every torrent. They include service times, batch sizes, lock waits, cleaner and process counters.
* **A public [dashboard](dashboard/README.md)** that shows all this, with no database or external resources, in English and Chinese. It also ranks countries and clients, and compares IPv4 with IPv6, from a sample of the announces. Each network can count once, so that a few busy servers do not hide everybody else.
* **Updates that clients do not notice.** A new version goes on with the torrents, peers and statistics of the old one, see [below](#update-without-losing-peers).
* **Limits against made up peers,** [not compiled in](#limits-against-made-up-peers) by default: on all peers, on torrents, and per address. Clients that are known already never lose their place to them.
* **Handling of DMCA notices.** A page that says what to send and where, and `ot-block`, a command that blocks torrents without a restart.
* **Notes on [Linux kernel tuning](#linux-kernel-tuning)**, as a busy server can lose packets before the tracker sees them.

Like upstream, it works with BitTorrent v2 and hybrid torrents without any setting: v2 clients announce the first 20 bytes of the SHA-256 info
hash, as [BEP 52](https://www.bittorrent.org/beps/bep_0052.html) says. A hybrid torrent has two hashes and counts as two torrents.

| | upstream 2.x | neotracker |
| --- | ---: | ---: |
| CPU per announce, known peer | 1.95 µs | 1.39 µs |
| CPU per announce, new torrent | 2.56 µs | 1.51 µs |
| CPU per announce, torrent with 50,000 peers | 3.07 µs | 1.64 µs |
| Reading the XML statistics, 1 million torrents | 12.3 ms | 0.14 ms |

One UDP worker, 32 requests in flight, default settings, over loopback on a virtual ARM64 machine. Limited to one core and 1 GB, a test build
held 12 million peers in 608 MiB and answered 280,000 announces per second without losing any. Plan with 8 to 10 million in the long run, and
expect less on a real network. Conditions, more results and the cases that did not improve are in [PERFORMANCE.md](PERFORMANCE.md) (in Chinese).

Binaries, options and config files keep their opentracker names. Please report problems with this fork here, not to the original author. See
[Credits](#credits) and [License](#license).

![The dashboard: torrents, peers, completions and announces with their change over the last hour, and a chart of seeders and leechers](dashboard/screenshot.png)

A public tracker as its dashboard shows it. At that moment it handled 711 packets per second with 1.7% of one core, on a Xeon Platinum 8488C.

| Document | |
| --- | --- |
| [Dashboard and deployment guide](dashboard/README.md) | in Chinese |
| [Measurements](PERFORMANCE.md) | in Chinese |
| [Migration notes](MIGRATION.md), for users of the version based on the 2013 code | in Chinese |
| [Design decisions](DESIGN), including rejected ones | in English |
| [All options](opentracker.conf.sample), and the man pages `opentracker(1)` and `opentracker.conf(5)` | in English |

### Build

You need a C compiler, make and zlib. libowfat is no longer required.

	git clone https://github.com/EdmundFu-233/neotracker.git
	cd neotracker
	make
	./opentracker

This leaves you with `opentracker` and `opentracker.debug`, listening on port 6969 for TCP and UDP, IPv4 and IPv6. The kernel has to support
IPv6 sockets even if only IPv4 is used, so do not boot with `ipv6.disable=1`. If run as root, the tracker changes its root to the current
directory, or the one given with `-d`, and drops all privileges after binding its ports.

For a public tracker with a dashboard, install Go 1.22 or newer and run

	make public

This builds `opentracker-public`, which answers statistics to blessed addresses only and has no full scrapes, and `ot-dashboard`. To try both
on your own machine, start them in two terminals and open <http://127.0.0.1:8080/>:

	./opentracker-public -i 127.0.0.1 -p 6969 -P 6969 -A 127.0.0.1
	./ot-dashboard -interval 10s

The [deployment guide](dashboard/README.md) covers public servers. Options of the dashboard decide what else the page shows:

* `-announce udp://tracker.example.org:6969/announce` lists the addresses to copy, separated by commas.
* `-dmca dmca@example.org` adds a button at the top of the page, "DMCA / Block a torrent". It leads to a page with this address, what a notice has to contain and a template.
* `-geo dbip-country-lite.csv.gz` ranks countries. The guide says where to get the file, which is free.
* `-state FILE` keeps the charts and rankings when the dashboard is restarted.
* `-host=false` hides the CPU, memory and network figures of the machine. They are public otherwise.
* `-ena` shows the network limits of an Amazon EC2 instance even then: packets that were held back, and connections the security group can still track.

Features are chosen at the top of the `Makefile`, and compression by the files it includes from `Mk`:

* `-DWANT_ACCESSLIST_BLACK` or `-DWANT_ACCESSLIST_WHITE` control which torrents are tracked. Enable one of them, not both. With `-DWANT_DYNAMIC_ACCESSLIST` the list can be changed through FIFOs.
* `-DWANT_RESTRICT_STATS` and `-DWANT_RESTRICT_FULLSCRAPE` limit statistics and full scrapes to blessed addresses.
* `-DWANT_FULLSCRAPE` is on by default. Comment it out to disable full scrapes.
* `-DWANT_PEER_LIMITS` adds [limits against made up peers](#limits-against-made-up-peers). The one per address costs about 4% more CPU time per announce.
* `-DWANT_SYNC_LIVE` keeps a cluster of trackers in sync.
* `-DWANT_IP_FROM_QUERY_STRING` believes the address a client claims to have. For debugging only.
* `-DWANT_IP_FROM_PROXY` takes the client address from a trusted reverse proxy.
* `make public CFLAGS="-O3 -march=x86-64-v3 -mtune=sapphirerapids"` builds for every x86 CPU with AVX2, scheduled for 4th generation Xeons. `-march=native` is for the CPU of this machine, AVX-512 included. Neither runs on older ones. Do not expect much: on an EPYC Turin AVX2 saved up to 15% of the tracker's own time per request and AVX-512 nothing more, but [85% or more of the total](PERFORMANCE.md) is the kernel's. `python3 tests/bench_arch.py x86-64 x86-64-v3 native` measures it.
* `make OT_BUCKET_BITS=10` builds with 1024 buckets, upstream's default, to save about 2 MiB on small machines.

### Configure

[opentracker.conf.sample](opentracker.conf.sample) documents every option. Pass the file with `-f`. A public UDP tracker with local statistics
needs little more than

	listen.udp [::]:6969 workers=2
	listen.tcp 127.0.0.1:6969
	access.stats 127.0.0.1

`access.stats` is for `opentracker-public` and other builds with `-DWANT_RESTRICT_STATS`. Without it, everybody who reaches the HTTP port can
read the statistics.

These can be changed without recompiling, here with their defaults:

	# Minutes until clients announce again, and by how much this varies in either direction
	tracker.announce_interval 30
	tracker.announce_jitter 3
	# Minutes until a peer that does not come back is dropped
	tracker.peer_timeout 45

A longer interval means fewer requests and more peers that are already gone. Keep the timeout well above it. Comments need a line of their own.

An access list holds one hexadecimal info hash per line. Send `SIGHUP` to have it read again. For blacklists, [tools/ot-block](tools/ot-block) does
both, takes magnet links as well and checks that the tracker follows. It needs Python 3:

	sudo ot-block add 'magnet:?xt=urn:btih:...' -m "DMCA 2026-001"
	sudo ot-block remove 0123456789abcdef0123456789abcdef01234567
	ot-block list

`opentracker-public` has blacklists compiled in, other builds need `-DWANT_ACCESSLIST_BLACK`. Both need `access.blacklist` in the config.

Statistics are at `/stats`. `/stats?mode=everything` returns XML including the runtime figures, `mode=top10` the largest torrents. Other modes
produce MRTG style output: `peer, conn, scrp, udp4, tcp4, torr, fscr, completed, syncs`. `mode=statedump` writes what `-l` can load again. Builds with
`-DWANT_RESTRICT_STATS` also have `mode=sources`, a sample of the networks and clients that announces come from.

### Limits against made up peers

Anybody can announce peers that do not exist, and one machine can fill several GB of memory with them within minutes. Limits prevent that. They are
not part of a normal build, as they cost CPU time:

	make public CPPFLAGS=-DWANT_PEER_LIMITS

Each is off until it is set in the config:

	tracker.max_peers 10000000
	tracker.max_torrents 10000000
	# Per IPv4 address or IPv6 /64 network, over all torrents
	tracker.max_peers_per_ip 100000

Whoever is known already is served as always. A newcomer that finds no place still gets peers, but is not added to the list. 10 million peers take
up to 1.4 GB if each has a torrent of its own. Seedboxes and shared addresses have many peers, so be generous with the last one:
on a public tracker with 790,000 peers, the busiest address announced 1,369 within five minutes, which makes about 16,000 over its peer timeout of an hour.

| CPU time per announce | New peer | Known peer |
| --- | ---: | ---: |
| Not compiled in | 1.89 µs | 1.84 µs |
| Compiled in, no limit set | 1.93 µs | 1.84 µs |
| `max_peers` and `max_torrents` | 1.90 µs | 1.84 µs |
| All three | 1.98 µs | 1.92 µs |

One UDP worker, 1 million peers on 200,000 addresses, over loopback on a virtual ARM64 machine. Single runs differ by up to 8%, so only the last line
is a real difference. `max_peers_per_ip` also takes 8 MiB. A build without this option warns if the config has limits, and goes on without them.

### Update without losing peers

A tracker that is restarted usually knows nobody until all clients have announced again, which takes half an hour or more. This one can save
everything it knows when it is stopped, and go on from there when it is started: torrents, peers and how long ago they were seen, statistics, and
the key of the connection ids that clients hold.

**Once,** name a file in the config, and let the tracker write there. For a systemd service called `neotracker`:

	echo 'tracker.state_file /var/lib/neotracker/state' | sudo tee -a /etc/neotracker/tracker.conf
	sudo systemctl edit neotracker          # add the lines [Service] and StateDirectory=neotracker
	sudo install -m 755 tools/ot-update /usr/local/bin/
	sudo ot-update ./opentracker-public --lose-peers

**This first update still loses the peers** if the running version is older than this feature, as it can not save them. `--lose-peers` says that
you know. The [deployment guide](dashboard/README.md) has the same for the dashboard, which keeps its charts and rankings with `-state`.

**From then on,** updates need no more than

	make public
	sudo ot-update ./opentracker-public --dashboard ./ot-dashboard

[ot-update](tools/ot-update) checks that the new program runs on this machine, exchanges the two and compares the numbers of peers. If anything goes
wrong, it puts the old version back, along with its peers. It needs Python 3. A plain `systemctl restart`, and a regular reboot of the machine,
keep the peers as well.

| Peers, torrents | No answers for | State file | Measured on |
| --- | ---: | ---: | --- |
| 850 thousand, 570 thousand | 0.33 s, 0.66 s the first time | about 30 MB | Vultr, 2 threads of an EPYC Turin |
| 3.2 million, 1 million | 0.6 s | 66 MB | virtual ARM64 machine |

No peer was lost and no connection id refused in these tests. Clients whose request got lost in between send it again after some seconds.

* `<state_kept>1</state_kept>` in the statistics means that the state is going to be saved. If it can not be, the tracker says why when it starts.
* The file holds the addresses of all peers. Only the tracker's user can read it, and it is removed once it has been loaded.
* Nothing is saved when the tracker crashes, is killed, or the machine loses power. A damaged file is not used, and the tracker starts empty.

### Linux kernel tuning

The defaults are fine for a small tracker. On a busy public one, packets are usually lost in the kernel before opentracker sees them. The
values below are starting points, not measured optima. Apply one change at a time and watch the counters at the end of this section.

**1. Skip connection tracking for tracker UDP.** Every client otherwise occupies a conntrack entry, and new packets are dropped once the table
is full. The tracker can not count those. This matters most on hosts with a stateful firewall, and with little memory: by default Linux tracks
262144 connections above 4 GiB, 65536 above 1 GiB, and fewer than 8192 below that, each for up to two minutes. With a table of 7680, a test at
5,000 requests per second [lost 15% of them](PERFORMANCE.md). With nftables, for port 6969:

	table inet neotracker {
		chain prerouting {
			type filter hook prerouting priority raw; policy accept;
			udp dport 6969 notrack
		}
		chain output {
			type filter hook output priority raw; policy accept;
			udp sport 6969 notrack
		}
	}

Untracked packets no longer match `ct state established`, so your firewall must accept UDP port 6969 explicitly in both directions. Do not use
this if the port is forwarded by NAT, which includes published Docker ports. Use host networking there.

**2. Enlarge the UDP socket buffers.** opentracker raises its receive buffers to 4 MiB if it is started as root, and to what `rmem_max` permits
otherwise. A larger `rmem_default` is left alone. Unless you start it as root, put this in `/etc/sysctl.d/90-neotracker.conf`, run
`sysctl --system`, then restart the tracker, as existing sockets keep their old size:

	# Absorb bursts while the tracker is busy (usual default: 212992)
	net.core.rmem_default = 4194304
	net.core.wmem_default = 4194304
	# Packets queued per CPU between network card and socket, used with RPS (default: 1000)
	net.core.netdev_max_backlog = 16384
	# The UDP socket is never connected, so skip the early socket lookup
	net.ipv4.udp_early_demux = 0

On Linux every UDP worker has a socket of its own, and with it a buffer of this size. `rmem_default` and `wmem_default` apply to other programs'
UDP sockets as well. Larger buffers absorb bursts. They do not help if the tracker is permanently too slow, and only add delay then.

**3. Spread interrupts over CPUs.** First check with `mpstat -P ALL 1` whether a single CPU is saturated by `%soft`. If the network card has
several queues, enable them and include the UDP ports in the hash, as many drivers only use the addresses:

	ethtool -l eth0
	ethtool -L eth0 combined 4
	ethtool -N eth0 rx-flow-hash udp4 sdfn

With only one queue, as on many small VPS, let the kernel distribute packets (RPS). The value is a hexadecimal CPU mask, here CPUs 0 and 1:

	echo 3 > /sys/class/net/eth0/queues/rx-0/rps_cpus

If a tracker thread itself saturates one CPU while others are idle, raise `listen.udp.workers`. One worker per CPU is a good start. The kernel
assigns clients to workers by a hash of their address and port, so a test from a single client socket only ever reaches one of them.

**4. On a server with a single CPU,** one UDP worker is enough. `listen.udp.gather 250` has it answer requests in groups, which cuts CPU usage by
half or more between about 16,000 and 200,000 requests per second, for answers that take up to 0.4 ms longer. It is off by default, because
load generators that wait for answers get much slower with it. See the [measurements](PERFORMANCE.md).

**5. On Amazon EC2,** security groups track connections as well, outside of the machine and up to a limit that depends on the instance type. Tracker
traffic is [exempt](https://docs.aws.amazon.com/AWSEC2/latest/UserGuide/security-group-connection-tracking.html#untracked-connections) if the group
admits the port from `0.0.0.0/0`, and `::/0` for IPv6, and lets everything out to both. Packets beyond the limits for packet rate, bandwidth and
connections are delayed or dropped where neither the tracker nor the kernel can count them. The network card can, and `ot-dashboard -ena` shows it:

	ethtool -S ens5 | grep allowance

**6. Only when serving HTTP announces to the public,** raise the file descriptor limit, for example `LimitNOFILE=1048576` in the systemd unit,
and the queue for new connections. `listen.tcp.workers` spreads the work, use at least 2. A UDP tracker with local statistics needs neither.

	net.ipv4.tcp_max_syn_backlog = 16384

**Check the result.** The [dashboard](dashboard/README.md) shows most of these counters, along with batch sizes, service times and
lock waits. They should not grow under load:

	nstat -az UdpInErrors UdpRcvbufErrors UdpSndbufErrors Udp6InErrors Udp6RcvbufErrors Udp6SndbufErrors
	ethtool -S eth0 | grep -iE 'drop|miss|err'
	awk '{print "cpu" NR-1, "dropped", $2, "squeezed", $3}' /proc/net/softnet_stat   # hexadecimal
	cat /proc/sys/net/netfilter/nf_conntrack_count /proc/sys/net/netfilter/nf_conntrack_max

* `UdpRcvbufErrors`: the tracker did not read fast enough. Larger buffers, or more UDP workers.
* `dropped` in softnet_stat: raise `netdev_max_backlog`. `squeezed`: spread interrupts, or raise `net.core.netdev_budget`.
* `nf_conntrack_count` close to `nf_conntrack_max`: use `notrack` as above, or raise the limit. The dashboard warns at 80%.
* Drops on the card: raise the ring size with `ethtool -G`, and check the packet rate limit of your provider.

For capacity planning, expect roughly *peers / announce interval in seconds* announces per second, plus connects, scrapes, retries and bursts.
With the default of 30 minutes, ten million peers are about 5,600 announces per second, with 45 minutes about 3,700.

FreeBSD users may want to look at the TUNING section of `opentracker.conf(5)`, and at these:

	sysctl kern.ipc.somaxconn=1024
	sysctl kern.ipc.nmbclusters=32768
	sysctl net.inet.tcp.msl=10000
	sysctl kern.maxfiles=10240

### Development

`make check-all` runs the unit and integration tests, also with sanitizers. `make check-local` tests the public build and the dashboard.
[DESIGN](DESIGN) explains the decisions behind the code, including where this fork differs. Upstream is merged with

	git remote add upstream git://erdgeist.org/opentracker
	git fetch upstream && git merge upstream/master

Earlier versions of this fork were based on code from 2013, by way of [masroore/opentracker](https://github.com/masroore/opentracker). They are kept in the branch `legacy/2013-base`.

### Credits

neotracker exists thanks to *opentracker* and its author. If you use this fork, please credit the original project:

> opentracker, Dirk Engling (erdgeist), https://erdgeist.org/arts/software/opentracker/

*opentracker* was written by Dirk Engling, who likes to hear from happy customers. His mail address is erdgeist@erdgeist.org


Thanks from the original author:

A project like this one is impossible without lots of help from friends. It is powered by beer, much energy and love, batches of bug reports and support on the operating system integration side by denis, taklamakan, cryx, supergrobi and – his libowfat always on the bleeding edge – Fefe. Thanks are also due to Hannes for helping me out with designing internal data representation.


### License

opentracker, and with it this fork, is considered [beer ware](https://en.wikipedia.org/wiki/Beerware).
