// Public, read-only projection of opentracker's private statistics.
package main

import (
	"embed"
	"encoding/json"
	"encoding/xml"
	"errors"
	"flag"
	"io"
	"log"
	"net/http"
	"net/url"
	"strings"
	"sync/atomic"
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
	return &s, nil
}

type point [6]uint64 // Unix seconds, seeds, leechers, torrents, completed, announces

type snapshot struct {
	Online   bool
	Interval int64
	Updated  int64
	Announce []string
	Stats    *stats
	History  map[int][]point
}

type dashboard struct {
	payload atomic.Pointer[[]byte]
	state   snapshot
	points  []point
}

// Only the collector touches mutable samples. Readers share serialized bytes.
func (d *dashboard) publish(now int64, s *stats) {
	v := &d.state
	v.Online = s != nil
	if s != nil {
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
	case "/", "/app.js", "/style.css", "/globe.svg", "/mark.svg":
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

func main() {
	listen := flag.String("listen", "127.0.0.1:8080", "HTTP listen address")
	source := flag.String("source", "http://127.0.0.1:6969/stats?mode=everything", "private XML URL")
	interval := flag.Duration("interval", time.Minute, "time between polls (10s to 10m)")
	announce := flag.String("announce", "", "comma-separated public announce URLs")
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
	client := &http.Client{Timeout: 8 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	d.publish(time.Now().Unix(), nil)
	go func() {
		ticker := time.NewTicker(*interval)
		defer ticker.Stop()
		for {
			s, err := collect(client, *source)
			if err != nil {
				log.Print(err)
			}
			d.publish(time.Now().Unix(), s)
			<-ticker.C
		}
	}()
	server := &http.Server{Addr: *listen, Handler: d, ReadTimeout: 5 * time.Second, WriteTimeout: 10 * time.Second, IdleTimeout: 60 * time.Second, MaxHeaderBytes: 16384}
	log.Println("dashboard listening on", *listen)
	log.Fatal(server.ListenAndServe())
}
