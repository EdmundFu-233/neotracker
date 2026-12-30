// Public, read-only projection of opentracker's private statistics.
package main

import (
	"bytes"
	"embed"
	"encoding/json"
	"encoding/xml"
	"errors"
	"flag"
	"html/template"
	"io"
	"log"
	"net/http"
	"net/mail"
	"net/url"
	"os"
	"os/signal"
	"strings"
	"sync/atomic"
	"syscall"
	"time"
)

//go:embed web/*
var assets embed.FS

type stats struct {
	XMLName   xml.Name `xml:"stats" json:"-"`
	Uptime    *uint64  `xml:"uptime"`
	Torrents  *uint64  `xml:"torrents>count_iterator"`
	Peers     *uint64  `xml:"peers>count"`
	Seeds     *uint64  `xml:"seeds>count"`
	Completed *uint64  `xml:"completed>count"`
	TCP       *uint64  `xml:"connections>tcp>announce"`
	UDP       *uint64  `xml:"connections>udp>announce"`
	TCPScrape *uint64  `xml:"connections>tcp>scrape"`
	UDPScrape *uint64  `xml:"connections>udp>scrape"`
	Accept    *uint64  `xml:"connections>tcp>accept"`
	Connect   *uint64  `xml:"connections>udp>connect"`

	// Not every tracker reports what follows
	Datagrams uint64   `xml:"connections>udp>overall"`
	Mismatch  uint64   `xml:"connections>udp>missmatch"`
	Renew     []uint64 `xml:"debug>renew>count"`
	Errors    []struct {
		Code  string `xml:"code,attr"`
		Count uint64 `xml:",chardata"`
	} `xml:"debug>http_error>count"`
	Runtime *trackerRuntime `xml:"runtime"`

	at time.Time
}

type trackerRuntime struct {
	Events    string  `xml:"events"`
	Version   string  `xml:"version"`
	Commit    string  `xml:"commit"`
	Blacklist *uint64 `xml:"blacklist"`
	StateKept uint64  `xml:"state_kept"` // the next version goes on with the same peers
	Timers    struct {
		AnnounceInterval uint64 `xml:"announce_interval"` // seconds
		AnnounceJitter   uint64 `xml:"announce_jitter"`
		PeerTimeout      uint64 `xml:"peer_timeout"`
		TorrentTimeout   uint64 `xml:"torrent_timeout"`
		ConnectionIDAge  uint64 `xml:"connection_id_age"`
		CleanSweep       uint64 `xml:"clean_sweep"`
		CleanSleepUS     uint64 `xml:"clean_sleep_us"`
	} `xml:"timers"`
	Limits *struct {
		Peers           uint64 `xml:"peers"`
		Torrents        uint64 `xml:"torrents"`
		PeersPerIP      uint64 `xml:"peers_per_ip"`
		RefusedPeers    uint64 `xml:"refused_peers"`
		RefusedTorrents uint64 `xml:"refused_torrents"`
		RefusedPerIP    uint64 `xml:"refused_per_ip"`
	} `xml:"limits"` // only if there are any
	Buckets struct {
		Count          uint64 `xml:"count"`
		Empty          uint64 `xml:"empty"`
		Largest        uint64 `xml:"largest"`
		Stalls         uint64 `xml:"stalls"`
		StallNS        uint64 `xml:"stall_ns"`
		StallLongestNS uint64 `xml:"stall_longest_ns"`
	} `xml:"buckets"`
	Cleaner struct {
		Sweeps          uint64 `xml:"sweeps"`
		BusyNS          uint64 `xml:"busy_ns"`
		LongestLockNS   uint64 `xml:"longest_lock_ns"`
		BucketsPerWake  uint64 `xml:"buckets_per_wake"`
		ExpiredPeers    uint64 `xml:"expired_peers"`
		ExpiredTorrents uint64 `xml:"expired_torrents"`
	} `xml:"cleaner"`
	Process struct {
		Seconds           *uint64 `xml:"seconds"` // unlike the uptime, starts over with every update
		UserUS            uint64  `xml:"user_us"`
		SystemUS          uint64  `xml:"system_us"`
		PeakRSSKiB        uint64  `xml:"peak_rss_kib"`
		PageFaults        uint64  `xml:"page_faults"`
		SwitchesVoluntary uint64  `xml:"switches_voluntary"`
		SwitchesForced    uint64  `xml:"switches_forced"`
	} `xml:"process"`
	UDP struct {
		BatchLimit uint64   `xml:"batch_limit"`
		Batches    uint64   `xml:"batches"`
		HandleNS   uint64   `xml:"handle_ns"`
		SendNS     uint64   `xml:"send_ns"`
		Unsent     uint64   `xml:"unsent"`
		Batch      []uint64 `xml:"batch"`
		Latency    []uint64 `xml:"latency"`
	} `xml:"udp"`
	Workers []struct {
		Requests uint64 `xml:"requests,attr"`
		BusyNS   uint64 `xml:"busy_ns,attr"`
	} `xml:"worker"`
}

// What happened between two samples, or since the tracker was started if there
// is only one. Pointers are nil if there was nothing to divide by.
type rates struct {
	Seconds   float64
	Datagrams float64 // per second, as is everything up to Faults
	HTTP      float64
	Announces float64
	Scrapes   float64
	Connects  float64
	Switches  float64
	Faults    float64
	CPUUser   float64 // percent of one core
	CPUSystem float64
	BatchSize *float64 // datagrams per system call
	HandleNS  *float64 // per datagram
	SendNS    *float64
	Rejected  *float64 // percent of udp announces and scrapes, for their connection id
	Latency   []uint64 // slot i counts below 1024<<i ns, the last one is open
	Batch     []uint64 // slot i counts batches from 1<<i datagrams
}

func difference(after, before []uint64) []uint64 {
	list := append([]uint64(nil), after...)
	for i := range list {
		if i < len(before) {
			list[i] -= before[i]
		}
	}
	return list
}

func ratesBetween(before, after *stats) *rates {
	if after.Runtime == nil {
		return nil
	}
	seconds := float64(*after.Uptime)
	if before != nil && before.Runtime != nil && *before.Uptime <= *after.Uptime && before.Runtime.UDP.Batches <= after.Runtime.UDP.Batches &&
		*before.Accept <= *after.Accept {
		seconds = after.at.Sub(before.at).Seconds()
	} else {
		zero := func() *uint64 { return new(uint64) }
		before = &stats{TCP: zero(), UDP: zero(), TCPScrape: zero(), UDPScrape: zero(), Accept: zero(), Connect: zero(), Runtime: &trackerRuntime{}}
	}
	if seconds <= 0 {
		return nil
	}
	a, b := after.Runtime, before.Runtime
	per := func(after, before uint64) float64 { return float64(after-before) / seconds }
	// What the kernel counts for a process does not survive an update
	p, q, running := a.Process, b.Process, seconds
	if p.Seconds != nil && (float64(*p.Seconds) < seconds || q.Seconds != nil && *p.Seconds < *q.Seconds) {
		q, running = trackerRuntime{}.Process, float64(max(*p.Seconds, 1))
	}
	used := func(after, before uint64) float64 { return float64(after-before) / running }
	r := &rates{
		Seconds:   seconds,
		Datagrams: per(after.Datagrams, before.Datagrams),
		HTTP:      per(*after.Accept, *before.Accept),
		Announces: per(*after.TCP+*after.UDP, *before.TCP+*before.UDP),
		Scrapes:   per(*after.TCPScrape+*after.UDPScrape, *before.TCPScrape+*before.UDPScrape),
		Connects:  per(*after.Connect, *before.Connect),
		Switches:  used(p.SwitchesVoluntary+p.SwitchesForced, q.SwitchesVoluntary+q.SwitchesForced),
		Faults:    used(p.PageFaults, q.PageFaults),
		CPUUser:   used(p.UserUS, q.UserUS) / 10000,
		CPUSystem: used(p.SystemUS, q.SystemUS) / 10000,
		Latency:   difference(a.UDP.Latency, b.UDP.Latency),
		Batch:     difference(a.UDP.Batch, b.UDP.Batch),
	}
	// Requests for a connection id can not have a wrong one
	rejected := after.Mismatch - before.Mismatch
	if checked := rejected + *after.UDP - *before.UDP + *after.UDPScrape - *before.UDPScrape; checked > 0 {
		v := 100 * float64(rejected) / float64(checked)
		r.Rejected = &v
	}
	// The slots add up to exactly the datagrams that were timed
	var timed uint64
	for _, n := range r.Latency {
		timed += n
	}
	if batches := a.UDP.Batches - b.UDP.Batches; timed > 0 && batches > 0 {
		ratio := func(total uint64, by uint64) *float64 { v := float64(total) / float64(by); return &v }
		r.BatchSize = ratio(timed, batches)
		r.HandleNS = ratio(a.UDP.HandleNS-b.UDP.HandleNS, timed)
		r.SendNS = ratio(a.UDP.SendNS-b.UDP.SendNS, timed)
	}
	return r
}

func collect(client *http.Client, source string) (*stats, error) {
	resp, err := client.Get(source)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		return nil, errors.New(resp.Status)
	}
	data, err := io.ReadAll(io.LimitReader(resp.Body, 65537))
	if err != nil {
		return nil, err
	}
	var s stats
	if len(data) > 65536 || xml.Unmarshal(data, &s) != nil ||
		s.Uptime == nil || s.Torrents == nil || s.Peers == nil || s.Seeds == nil ||
		s.Completed == nil || s.TCP == nil || s.UDP == nil || s.TCPScrape == nil ||
		s.UDPScrape == nil || s.Accept == nil || s.Connect == nil || *s.Seeds > *s.Peers {
		return nil, errors.New("invalid tracker statistics")
	}
	s.at = time.Now()
	return &s, nil
}

type point [6]uint64 // Unix seconds, seeds, leechers, torrents, completed, announces

type snapshot struct {
	Online   bool
	Interval int64
	Updated  int64
	Announce []string
	Stats    *stats
	Rates    *rates
	Host     *host     `json:",omitempty"`
	Audience *audience `json:",omitempty"`
	Limits   *limits   `json:",omitempty"` // of Amazon EC2
	DMCA     bool      `json:",omitempty"` // there is a page /dmca
	History  map[int][]point
}

type dashboard struct {
	payload atomic.Pointer[[]byte]
	state   snapshot
	points  []point
	dmca    []byte // the page, or nil
}

// Only the collector touches mutable samples. Readers share serialized bytes.
func (d *dashboard) publish(now int64, s *stats) {
	v := &d.state
	v.Online = s != nil
	if s != nil {
		v.Rates = ratesBetween(v.Stats, s)
		v.Stats = s
		v.Updated = now
		d.points = append(d.points, point{uint64(now), *s.Seeds, *s.Peers - *s.Seeds, *s.Torrents, *s.Completed, *s.TCP + *s.UDP})
	}
	for len(d.points) > 0 && int64(d.points[0][0]) < now-86400 {
		d.points = d.points[1:]
	}
	v.History = make(map[int][]point)
	for _, h := range []int{1, 6, 24} {
		// Keep the last observation per time bucket. Missing buckets remain gaps.
		width := int64(h * 3600 / 180)
		var series []point
		for _, p := range d.points {
			t := int64(p[0])
			if t < now-int64(h*3600) {
				continue
			}
			n := len(series)
			if n > 0 && int64(series[n-1][0])/width == t/width {
				series[n-1] = p
			} else {
				series = append(series, p)
			}
		}
		v.History[h] = series
	}
	data, err := json.Marshal(v)
	if err != nil {
		log.Fatal(err)
	}
	d.payload.Store(&data)
}

func (d *dashboard) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	h := w.Header()
	h.Set("Content-Security-Policy", "default-src 'self'; frame-ancestors 'none'; base-uri 'none'; object-src 'none'")
	h.Set("X-Content-Type-Options", "nosniff")
	h.Set("Referrer-Policy", "no-referrer")
	if r.Method != "GET" && r.Method != "HEAD" {
		h.Set("Allow", "GET, HEAD")
		http.Error(w, "Method not allowed", 405)
		return
	}
	switch r.URL.Path {
	case "/api/status":
		h.Set("Cache-Control", "public, max-age=5")
		h.Set("Content-Type", "application/json")
		w.Write(*d.payload.Load())
	case "/dmca":
		if d.dmca == nil {
			http.NotFound(w, r)
			return
		}
		h.Set("Cache-Control", "public, max-age=300")
		h.Set("Content-Type", "text/html; charset=utf-8")
		w.Write(d.dmca)
	case "/", "/common.js", "/app.js", "/dmca.js", "/style.css", "/globe.svg", "/mark.svg":
		path := r.URL.Path
		if path == "/" {
			path = "/index.html"
		}
		h.Set("Cache-Control", "public, max-age=300")
		http.ServeFileFS(w, r, assets, "web"+path)
	default:
		http.NotFound(w, r)
	}
}

// The page that says how to send a DMCA notice, and to whom
func (d *dashboard) acceptNotices(address string) error {
	if parsed, err := mail.ParseAddress(address); err != nil || parsed.Address != address {
		return errors.New("not a mail address: " + address)
	}
	page, err := template.ParseFS(assets, "web/dmca.html")
	if err != nil {
		return err
	}
	var out bytes.Buffer
	if err = page.Execute(&out, map[string]any{"Address": address, "Announce": d.state.Announce}); err != nil {
		return err
	}
	d.dmca, d.state.DMCA = out.Bytes(), true
	return nil
}

func main() {
	listen := flag.String("listen", "127.0.0.1:8080", "HTTP listen address")
	source := flag.String("source", "http://127.0.0.1:6969/stats?mode=everything", "private XML URL")
	interval := flag.Duration("interval", time.Minute, "time between polls (10s to 10m)")
	showHost := flag.Bool("host", true, "publish CPU, memory and network figures of this machine (Linux)")
	showLimits := flag.Bool("ena", false, "publish the network limits of this Amazon EC2 instance, even with -host=false")
	announce := flag.String("announce", "", "comma-separated public announce URLs")
	dmca := flag.String("dmca", "", "mail address for DMCA notices, shown on a page of its own")
	geo := flag.String("geo", "", "IP to country list in CSV, may be gzipped, to rank where announces come from")
	state := flag.String("state", "", "file that keeps the charts and rankings when the dashboard is updated or restarted")
	flag.Parse()
	if *interval < 10*time.Second || *interval > 10*time.Minute || *interval%time.Second != 0 {
		log.Fatal("invalid interval")
	}
	d := &dashboard{}
	d.state.Interval = int64(*interval / time.Second)
	for _, raw := range strings.Split(*announce, ",") {
		raw = strings.TrimSpace(raw)
		if raw == "" {
			continue
		}
		u, err := url.Parse(raw)
		if err != nil || u.Hostname() == "" || u.User != nil || u.RawQuery != "" || u.Fragment != "" || (u.Scheme != "udp" && u.Scheme != "http" && u.Scheme != "https") {
			log.Fatal("invalid public announce URL")
		}
		d.state.Announce = append(d.state.Announce, raw)
	}
	if *dmca != "" {
		if err := d.acceptNotices(*dmca); err != nil {
			log.Fatal(err)
		}
	}
	client := &http.Client{Timeout: 8 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	sampler := &hostSampler{proc: "/proc"}
	allowed := &limitSampler{required: *showLimits, read: func() (map[string]uint64, error) { return cardStatistics(sampler.defaultInterface()) }}
	visitors := &audienceSampler{source: strings.Replace(*source, "mode=everything", "mode=sources", 1), geo: *geo}
	if *state != "" {
		if err := d.load(*state, visitors, allowed, time.Now()); err != nil {
			log.Printf("%s was not used: %v", *state, err)
		}
	}
	d.publish(time.Now().Unix(), nil)
	stop := make(chan os.Signal, 1)
	signal.Notify(stop, os.Interrupt, syscall.SIGTERM)
	go func() {
		ticker := time.NewTicker(*interval)
		defer ticker.Stop()
		for {
			s, err := collect(client, *source)
			if err != nil {
				log.Print(err)
			}
			if *showHost {
				d.state.Host = sampler.sample(time.Now())
			}
			if *showHost || *showLimits {
				d.state.Limits = allowed.sample(time.Now())
			}
			if s != nil && s.Runtime != nil && s.Runtime.Version != "" {
				d.state.Audience = visitors.sample(client, time.Now())
			}
			d.publish(time.Now().Unix(), s)
			select {
			case <-ticker.C:
			case <-stop:
				if *state != "" {
					if err := d.save(*state, visitors, allowed); err != nil {
						log.Fatal(err)
					}
				}
				os.Exit(0)
			}
		}
	}()
	server := &http.Server{Addr: *listen, Handler: d, ReadTimeout: 5 * time.Second, WriteTimeout: 10 * time.Second, IdleTimeout: 60 * time.Second, MaxHeaderBytes: 16384}
	log.Println("dashboard listening on", *listen)
	log.Fatal(server.ListenAndServe())
}
