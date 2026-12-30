package main

import (
	"bufio"
	"compress/gzip"
	"encoding/binary"
	"errors"
	"io"
	"log"
	"net/http"
	"net/netip"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"
)

// Countries, address families and clients of the last 24 hours, from a sample
// of the announces. The tracker hands out networks (/24 and /48), they are
// turned into countries here and forgotten. Only the sums are published.
type audience struct {
	Since     int64 // Unix seconds, when the oldest of these hours was first sampled
	Samples   uint64
	V6        uint64
	Countries []share `json:",omitempty"` // most frequent first
	Known     uint64  // samples with a country
	Places    int     // countries and territories seen
	Clients   []share `json:",omitempty"`
	Named     uint64  // samples with a client that has a name here
	DBIP      bool    `json:",omitempty"` // their license wants to be mentioned
	Networks  *reach  `json:",omitempty"` // each counted once
}

type share struct {
	Name  string
	Count uint64
}

type tally struct {
	Hour, Samples, V6 int64
	From              int64 // Unix seconds of its first sample, 0 in files of older versions
	Countries         map[country]uint64
	Clients           map[string]uint64
	Networks          *hourOfNetworks `json:",omitempty"` // not in files of older versions
}

type audienceSampler struct {
	source string // the tracker's mode=sources
	geo    string // file name, may be empty
	places places
	loaded time.Time // when the file was changed
	seen   map[string]uint64
	hours  [24]tally
	key    []byte // for the networks
}

const listed = 12 // entries of each ranking that are published

func (a *audienceSampler) sample(client *http.Client, now time.Time) *audience {
	a.reload()
	if err := a.fetch(client, now.Unix()); err != nil {
		log.Print(err)
	}
	return a.sum(now.Unix() / 3600)
}

func (a *audienceSampler) fetch(client *http.Client, now int64) error {
	resp, err := client.Get(a.source)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 { // an older tracker, or one that does not restrict its statistics
		return errors.New("announce samples: " + resp.Status)
	}
	return a.read(io.LimitReader(resp.Body, 16<<20), now)
}

// For every thread of the tracker a line "number total following", then the
// samples, oldest first.
func (a *audienceSampler) read(body io.Reader, now int64) error {
	hour := now / 3600
	bad := errors.New("invalid announce samples")
	t := &a.hours[hour%24]
	if t.Hour != hour || t.Countries == nil {
		*t = tally{Hour: hour, From: now, Countries: map[country]uint64{}, Clients: map[string]uint64{}}
	}
	if a.seen == nil {
		a.seen = map[string]uint64{}
	}
	lines := bufio.NewScanner(body)
	for lines.Scan() {
		f := strings.Fields(lines.Text())
		if len(f) != 3 {
			return bad
		}
		total, err := strconv.ParseUint(f[1], 10, 64)
		following, err2 := strconv.ParseUint(f[2], 10, 64)
		if err != nil || err2 != nil || following > total {
			return bad
		}
		fresh := total
		if last := a.seen[f[0]]; last <= total { // otherwise the tracker was restarted
			fresh = total - last
		}
		a.seen[f[0]] = total
		for i := uint64(0); i < following; i++ {
			if !lines.Scan() || len(lines.Text()) != 33 {
				return bad
			}
			net, err := strconv.ParseUint(lines.Text()[:16], 16, 64)
			id, err2 := strconv.ParseUint(lines.Text()[17:], 16, 64)
			if err != nil || err2 != nil {
				return bad
			}
			if following-i > fresh {
				continue
			}
			t.Samples++
			var where country
			if net>>56 == 6 {
				t.V6++
				where = a.places.v6.find(net << 16)
			} else {
				where = a.places.v4.find(net & 0xffffff << 8)
			}
			if where != (country{}) {
				t.Countries[where]++
			}
			name := clientName(id)
			if name != "" {
				t.Clients[name]++
			}
			a.addNetwork(t, now, net, where, name)
		}
	}
	return lines.Err()
}

func (a *audienceSampler) sum(hour int64) *audience {
	v := &audience{}
	countries, clients := map[string]uint64{}, map[string]uint64{}
	for i := range a.hours {
		t := &a.hours[i]
		if t.Samples == 0 || t.Hour <= hour-24 {
			continue
		}
		if start := max(t.From, t.Hour*3600); v.Since == 0 || start < v.Since {
			v.Since = start
		}
		v.Samples += uint64(t.Samples)
		v.V6 += uint64(t.V6)
		for c, n := range t.Countries {
			countries[string(c[:])] += n
			v.Known += n
		}
		for c, n := range t.Clients {
			clients[c] += n
			v.Named += n
		}
	}
	if v.Samples == 0 {
		return nil
	}
	v.Places = len(countries)
	v.Countries, v.Clients = ranking(countries), ranking(clients)
	v.DBIP = len(countries) > 0 && strings.Contains(filepath.Base(a.geo), "dbip")
	v.Networks = a.sumNetworks(hour)
	return v
}

func ranking(counts map[string]uint64) []share {
	var list []share
	for name, n := range counts {
		list = append(list, share{name, n})
	}
	sort.Slice(list, func(i, j int) bool {
		if list[i].Count != list[j].Count {
			return list[i].Count > list[j].Count
		}
		return list[i].Name < list[j].Name
	})
	return list[:min(len(list), listed)]
}

// ---------------------------------------------------------------- clients

// Peer ids start with "-", two letters for the client and its version. Anybody
// can send anything, so only names from this list are ever shown.
var clientNames = map[string]string{
	"7T": "aTorrent", "A2": "aria2", "AG": "Ares", "AZ": "Vuze", "BC": "BitComet", "BI": "BiglyBT", "BL": "BitLord", "BN": "Baidu Netdisk",
	"BT": "BitTorrent", "DE": "Deluge", "FD": "Free Download Manager", "FG": "FlashGet", "FW": "FrostWire", "GT": "anacrolix/torrent",
	"KT": "KTorrent", "LT": "libtorrent", "LW": "LimeWire", "MG": "MediaGet", "PI": "PicoTorrent", "QD": "QQDownload", "SD": "Xunlei",
	"SP": "BitSpirit", "TL": "Tribler", "TR": "Transmission", "TT": "TuoTu", "TX": "Tixati", "UE": "µTorrent", "UM": "µTorrent",
	"UT": "µTorrent", "UW": "µTorrent Web", "WD": "WebTorrent", "WW": "WebTorrent", "XF": "Xfplay", "XL": "Xunlei", "lt": "rTorrent",
	"qB": "qBittorrent",
}

func clientName(id uint64) string {
	var b [8]byte
	binary.BigEndian.PutUint64(b[:], id)
	switch {
	case b[0] == '-' && b[7] == '-':
		return clientNames[string(b[1:3])]
	case b[0] == 'M' && b[2] == '-':
		return "BitTorrent"
	case string(b[:3]) == "A2-":
		return "aria2"
	}
	return ""
}

// -------------------------------------------------------------- countries

type country [2]byte // ISO 3166, empty if unknown

func (c country) MarshalText() ([]byte, error) { return c[:], nil }

func (c *country) UnmarshalText(text []byte) error {
	if len(text) != 2 {
		return errors.New("not a country: " + string(text))
	}
	copy(c[:], text)
	return nil
}

// Sorted starts of ranges. IPv6 is only told apart by its first 64 bits.
type ranges struct {
	from []uint64
	in   []country
	next uint64 // first address after the last range
}

type places struct{ v4, v6 ranges }

func (r *ranges) find(address uint64) country {
	i := sort.Search(len(r.from), func(i int) bool { return r.from[i] > address })
	if i == 0 {
		return country{}
	}
	return r.in[i-1]
}

func (r *ranges) push(from uint64, c country) {
	if n := len(r.in); n == 0 || r.in[n-1] != c {
		r.from, r.in = append(r.from, from), append(r.in, c)
	}
}

func (r *ranges) add(from, to uint64, c country) error {
	if to < from || len(r.from) > 0 && from < r.from[len(r.from)-1] {
		return errors.New("ranges are not sorted")
	}
	if from > r.next {
		r.push(r.next, country{})
	}
	r.push(from, c)
	if to+1 > r.next {
		r.next = to + 1
	}
	return nil
}

// Lines of "first address,last address,country", as in DB-IP's free
// IP to Country Lite, compressed or not.
func readPlaces(in io.Reader) (places, error) {
	var p places
	buffered := bufio.NewReader(in)
	in = buffered
	if magic, _ := buffered.Peek(2); string(magic) == "\x1f\x8b" {
		unzipped, err := gzip.NewReader(buffered)
		if err != nil {
			return p, err
		}
		in = unzipped
	}
	lines := bufio.NewScanner(in)
	for lines.Scan() {
		f := strings.Split(strings.ReplaceAll(lines.Text(), `"`, ""), ",")
		if len(f) < 3 {
			return p, errors.New("expected first,last,country: " + lines.Text())
		}
		first, err := netip.ParseAddr(f[0])
		last, err2 := netip.ParseAddr(f[1])
		if err != nil || err2 != nil || first.Is4() != last.Is4() {
			return p, errors.New("not a range of addresses: " + lines.Text())
		}
		var c country
		if len(f[2]) == 2 && f[2] != "ZZ" {
			copy(c[:], f[2])
		}
		if first.Is4() {
			a, b := first.As4(), last.As4()
			err = p.v4.add(uint64(binary.BigEndian.Uint32(a[:])), uint64(binary.BigEndian.Uint32(b[:])), c)
		} else {
			a, b := first.As16(), last.As16()
			from, to := binary.BigEndian.Uint64(a[:8]), binary.BigEndian.Uint64(b[:8])
			// The rest of a /64 that was split belongs to its first part
			if from < p.v6.next && len(p.v6.from) > 0 {
				from = p.v6.next
			}
			if from <= to {
				err = p.v6.add(from, to, c)
			}
		}
		if err != nil {
			return p, err
		}
	}
	if len(p.v4.from)+len(p.v6.from) == 0 {
		return p, errors.New("no ranges")
	}
	for _, r := range []*ranges{&p.v4, &p.v6} {
		r.push(r.next, country{})
		// Room for growth is of no use from here on
		r.from, r.in = append([]uint64(nil), r.from...), append([]country(nil), r.in...)
	}
	return p, lines.Err()
}

// The file can be replaced while the dashboard runs
func (a *audienceSampler) reload() {
	if a.geo == "" {
		return
	}
	info, err := os.Stat(a.geo)
	if err != nil || info.ModTime().Equal(a.loaded) {
		if err != nil && a.loaded.IsZero() {
			log.Print(err)
		}
		return
	}
	a.loaded = info.ModTime()
	file, err := os.Open(a.geo)
	if err == nil {
		defer file.Close()
		var p places
		if p, err = readPlaces(file); err == nil {
			a.places = p
			log.Printf("%s: %d IPv4 and %d IPv6 ranges", a.geo, len(p.v4.from), len(p.v6.from))
		}
	}
	if err != nil {
		log.Printf("%s: %v", a.geo, err)
	}
}
