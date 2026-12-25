## neotracker - a performance-focused fork of opentracker

**neotracker** is a fork of [opentracker](https://erdgeist.org/arts/software/opentracker/), the open and free BitTorrent tracker written by
**Dirk Engling** (erdgeist). The design, the protocol implementation and most of the code are his work. This repository is forked from
[masroore/opentracker](https://github.com/masroore/opentracker), and adds:

* batched UDP input and output on Linux, faster torrent and peer lookups, and cheaper statistics ([measurements](PERFORMANCE.md))
* a public, self-contained [dashboard](dashboard/README.md)
* [Linux kernel tuning](#linux-kernel-tuning) notes for public trackers

Binaries, options and config files keep their opentracker names, so existing setups continue to work. Please report problems with this fork
here, not to the original author. See [Credits](#credits) and [License](#license).

The original documentation follows, with updates for this fork.

### About opentracker

**opentracker** is a open and free [bittorrent tracker](http://wiki.theory.org/BitTorrentSpecification) project. It aims for minimal resource usage and is intended to run at your wlan router. Currently it is deployed as an open and free tracker instance.


### Public dashboard

Run `make public` after building libowfat and installing Go 1.22 or newer.
This builds a separate IPv4 tracker with restricted statistics and no full
scrapes, plus a self-contained bilingual dashboard. The original `make`
target retains its existing defaults. See the [deployment guide](dashboard/README.md)
for local testing, public UDP, HTTPS, metrics and privacy. See the
[2 vCPU performance report](PERFORMANCE.md) for measurements and repeatable tests.

### Build instructions

You need [libowfat](https://github.com/masroore/libowfat) (http://www.fefe.de/libowfat/).


**Steps to go:**

Clone the [libowfat](https://github.com/masroore/libowfat) library:

	git clone git@github.com:masroore/libowfat.git
	cd libowfat
	make	
	cd ..
	
Clone this repository:

	git clone https://github.com/EdmundFu-233/neotracker.git
	cd neotracker
	make
	

That should leave you with an exectuable called `opentracker` and one debug version `opentracker.debug`.

This tracker is open in a sense that everyone announcing a torrent is welcome to do so and will be informed about anyone else announcing the same torrent. Unless
`-DWANT_IP_FROM_QUERY_STRING` is enabled (which is meant for debugging purposes only), only source IPs are accepted. The tracker implements a minimal set of
essential features only but was able respond to far more than 10000 requests per second on a Sun Fire 2200 M2 (thats where we found no more clients able to fire
more of our `testsuite.sh` script).

Some variables in opentracker's `Makefile` control features and behaviour of opentracker. Here they are:

* `-DWANT_V6` makes opentracker an IPv6-only tracker. More in the v6-section below.

* opentracker can deliver gzip compressed full scrapes. Enable this with `-DWANT_COMPRESSION_GZIP` option.

* Normally opentracker tracks any torrent announced to it. You can change that behaviour by enabling ONE of `-DWANT_ACCESSLIST_BLACK` or `-DWANT_ACCESSLIST_WHITE`. Note, that you have to provide a whitelist file in order to make opentracker do anything in the latter case. More in the closed mode section below.

* opentracker can run in a cluster. Enable this behaviour by enabling `-DWANT_SYNC_LIVE`. Note, that you have to configure your cluster before you can use opentracker when this option is on.

* Some statistics opentracker can provide are sensitive. You can restrict access to these statistics by enabling `-DWANT_RESTRICT_STATS`. See section statistics for more details.

* Fullscrapes is bittorrent's way to query a tracker for all tracked torrents. Since it's in the standard, it is enabled by default. Disable it by commenting out `-DWANT_FULLSCRAPE`.

* By default opentracker will only allow the connecting endpoint's IP address to be announced. Bittorrent standard allows clients to provide an IP address in its query string. You can make opentracker use this IP address by enabling -`DWANT_IP_FROM_QUERY_STRING`.

* Some experimental or older, deprecated features can be enabled by the -`DWANT_LOG_NETWORKS`, -`DWANT_SYNC_SCRAPE` or -`DWANT_IP_FROM_PROXY` switch.

Currently there is some packages for some linux distributions and OpenBSD around, but some of them patch Makefile and default config to make opentracker closed by default. I explicitly don't endorse those packages and will not give support for problems stemming from these missconfigurations.

Some tweaks you may want to try under FreeBSD:

	sysctl kern.ipc.somaxconn=1024
	sysctl kern.ipc.nmbclusters=32768
	sysctl net.inet.tcp.msl=10000
	sysctl kern.maxfiles=10240



### Linux kernel tuning

The defaults are fine for a small tracker. On a busy public one, packets are usually lost in the kernel before opentracker sees them. The
values below are starting points, not measured optima. Apply one change at a time and watch the counters at the end of this section.

**1. Skip connection tracking for tracker UDP.** Every client otherwise occupies a conntrack entry, and new packets are dropped once the table
is full. This matters most on hosts with a stateful firewall. With nftables, for port 6969:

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

**2. Enlarge the UDP socket buffers.** opentracker does not set buffer sizes itself, so it is the `default` values that count. Raising only
`rmem_max` and `wmem_max` has no effect. Put this in `/etc/sysctl.d/90-neotracker.conf`, run `sysctl --system`, then restart the tracker, as
existing sockets keep their old size:

	# Absorb bursts while the tracker is busy (usual default: 212992)
	net.core.rmem_default = 4194304
	net.core.wmem_default = 4194304
	# Packets queued per CPU between network card and socket, used with RPS (default: 1000)
	net.core.netdev_max_backlog = 16384
	# The UDP socket is never connected, so skip the early socket lookup
	net.ipv4.udp_early_demux = 0

`rmem_default` and `wmem_default` apply to other programs' UDP sockets as well. Larger buffers absorb bursts. They do not help if the tracker is
permanently too slow, and only add delay then.

**3. Spread interrupts over CPUs.** First check with `mpstat -P ALL 1` whether a single CPU is saturated by `%soft`. If the network card has
several queues, enable them and include the UDP ports in the hash, as many drivers only use the addresses:

	ethtool -l eth0
	ethtool -L eth0 combined 4
	ethtool -N eth0 rx-flow-hash udp4 sdfn

With only one queue, as on many small VPS, let the kernel distribute packets (RPS). The value is a hexadecimal CPU mask, here CPUs 0 and 1:

	echo 3 > /sys/class/net/eth0/queues/rx-0/rps_cpus

If the opentracker process itself saturates one CPU while others are idle, set `listen.udp.workers` *before* the `listen.udp` line in its config.

**4. Only when serving HTTP announces to the public,** raise the file descriptor limit, for example `LimitNOFILE=1048576` in the systemd unit,
and the queue for new connections. A UDP tracker with local statistics needs neither.

	net.ipv4.tcp_max_syn_backlog = 16384

**Check the result.** These counters should not grow under load:

	nstat -az UdpInErrors UdpRcvbufErrors UdpSndbufErrors
	ethtool -S eth0 | grep -iE 'drop|miss|err'
	awk '{print "cpu" NR-1, "dropped", $2, "squeezed", $3}' /proc/net/softnet_stat   # hexadecimal
	cat /proc/sys/net/netfilter/nf_conntrack_count /proc/sys/net/netfilter/nf_conntrack_max

* `UdpRcvbufErrors`: the tracker did not read fast enough. Larger buffers, or more UDP workers.
* `dropped` in softnet_stat: raise `netdev_max_backlog`. `squeezed`: spread interrupts, or raise `net.core.netdev_budget`.
* Drops on the card: raise the ring size with `ethtool -G`, and check the packet rate limit of your provider.

For capacity planning, clients return about every 30 minutes, so expect roughly *peers / 1800* announces per second, plus connects, scrapes,
retries and bursts. Ten million peers are about 5,600 announces per second.


### Invocation

`opentracker` can be run by just typing `./opentracker`. This will make opentracker bind to 0.0.0.0:6969 and happily serve all torrents presented to it. If ran as root, opentracker will immediately chroot to . (or any directory given with the `-d` option) and drop all priviliges after binding to whatever tcp or udp ports it is requested.

When options were few, *opentracker* used to accept all of them from command line. While this still is possible for most options, using them is quite unhandy: an example invocation would look like:

	./opentracker -i 23.23.23.7 -p 80 -P 80 -p 6969 -i 23.23.23.8 -p 80 -r http://www.mytorrentsite.com/ -d /usr/local/etc/opentracker -w mytorrents.list -A 127.0.0.1

opentracker now uses a config file that you can provide with the `-f` switch.


### Config file

*opentrackers* config file is very straight forward and a very well documented example config can be found in the file opentracker.conf.sample.


### Closed mode

While personally I like my tracker to be open, I can see that there's people that want to control what torrents to track – or not to track. If you've compiled *opentracker* with one of the accesslist-options (see Build instructions above), you can control which torrents are tracked by providing a file that contains a list of human readable info_hashes. An example whitelist file would look like:

	0123456789abcdef0123456789abcdef01234567
	890123456789abcdef0123456789abcdef012345

To make opentracker reload it's white/blacklist, send a `SIGHUP` unix signal.


### Statistics

Given its very network centric approach, talking to opentracker via http comes very naturally. Besides the `/announce` and `/scrape` paths, there is a third path you can access the tracker by: `/stats`. This request takes parameters, for a quick overview just inquire `/stats?mode=everything`.

Statistics have grown over time and are currently not very tidied up. Most modes were written to dump legacy-SNMP-style blocks that can easily be monitored by MRTG. These modes are: `peer, conn, scrp, udp4, tcp4, busy, torr, fscr, completed, syncs`. I'm not going to explain these here.

The `statedump` mode dumps non-recreatable states of the tracker so you can later reconstruct an *opentracker* session with the `-l` option. This is beta and wildly undocumented.

You can inquire opentracker's version (i.e. CVS versions of all its objects) using the version mode.


### Philosophy

A torrent tracker basically is an http-Server that collects all clients ip addresses into pools sorted by one of the request strings parameters and answers all other clients that specified this exact same parameter a list of all other recent clients. All technologies to implement this are around for more than twenty years. Still most implementations suck performancewise.

Utilizing the highly scalable server framework from [libowfat](https://github.com/masroore/libowfat), opentracker can easily serve multiple thousands of requests on a standard plastic WLAN-router, limited only by your kernels capabilities ;)

One important design decision of opentracker was to not store any data persistently. This reduces wear&tear on hard disks and eliminates problems with corrupt databases.


### Credits

neotracker exists thanks to *opentracker* and its author. If you use this fork, please credit the original project:

> opentracker, Dirk Engling (erdgeist), https://erdgeist.org/arts/software/opentracker/

*opentracker* was written by Dirk Engling, who likes to hear from happy customers. His mail address is erdgeist@erdgeist.org


Thanks from the original author:

A project like this one is impossible without lots of help from friends. It is powered by beer, much energy and love, batches of bug reports and support on the operating system integration side by denis, taklamakan, cryx, supergrobi and – his libowfat always on the bleeding edge – Fefe. Thanks are also due to Hannes for helping me out with designing internal data representation.


### License

opentracker, and with it this fork, is considered [beer ware](http://en.wikipedia.org/wiki/Beerware)

Although the libowfat library is under GPL, Felix von Leitner agreed that the compiled binary may be distributed under the same beer ware license as the source code for opentracker. However, we like to hear from happy customers.
