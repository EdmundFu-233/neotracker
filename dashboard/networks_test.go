package main

import (
	"encoding/json"
	"fmt"
	"math"
	"strings"
	"testing"
)

func TestSketch(t *testing.T) {
	a := &audienceSampler{key: []byte("0123456789abcdef")}
	for _, n := range []int{0, 1, 2, 10, 100, 1000, 4096, 10000, 20000, 50000, 200000, 2000000} {
		// Two halves that overlap, each twice, as from two hours
		var x, y sketch
		for i := 0; i < n; i++ {
			hash := a.hashNetwork(uint64(i))
			if i < n*2/3 || n < 3 {
				x.add(hash)
				x.add(hash)
			}
			if i >= n/3 {
				y.add(hash)
			}
		}
		var m merged
		m.add(x)
		m.add(y)
		// Four standard deviations, and all of the small ones to the last
		if off := math.Abs(float64(m.count()) - float64(n)); off > float64(n)*.065 || n <= 10 && off > 0 {
			t.Errorf("%d counted as %d", n, m.count())
		}
		if len(x) > sketchParts {
			t.Fatal(len(x))
		}
	}
}

func TestNetworksCountOnce(t *testing.T) {
	id := func(s string) string { return fmt.Sprintf(" %x", s) }
	a := &audienceSampler{places: places{v4: ranges{from: []uint64{0, 0x01000100}, in: []country{{'A', 'U'}, {'C', 'N'}}},
		v6: ranges{from: []uint64{0}, in: []country{{'D', 'E'}}}}}
	total := 0
	read := func(hour int64, samples ...string) *reach {
		total += len(samples)
		if err := a.read(strings.NewReader(ring(0, total, samples...)), hour*3600+7); err != nil {
			t.Fatal(err)
		}
		return a.sum(hour).Networks
	}
	var busy []string
	for i := 0; i < 500; i++ { // one server, all the time
		busy = append(busy, "0400000000010000"+id("-LT2070-"))
	}
	read(1000, busy...)
	v := read(1003, "0400000000010000"+id("-LT2070-"), "0400000000010001"+id("-qB5040-"), "0400000000010002"+id("-qB4500-"), "0400000000010002"+id("-LT2070-"),
		"0400000000010003"+id("<script>"), "060020010db80000"+id("-TR4000-"))
	if v.V4 != 4 || v.V6 != 1 || v.Known != 5 || v.Places != 3 || v.Since != 1000*3600+7 || v.Countries[0] != (share{"CN", 3}) || v.Countries[1] != (share{"AU", 1}) ||
		v.Clients[0] != (share{"libtorrent", 2}) || v.Clients[1] != (share{"qBittorrent", 2}) || v.Clients[2] != (share{"Transmission", 1}) || len(v.Clients) != 3 {
		t.Fatalf("%+v", v)
	}
	if by := a.sum(1003); by.Countries[0] != (share{"AU", 501}) || by.Samples != 506 {
		t.Fatalf("%+v", by)
	}
	// Seen again after a day, and gone if not
	if v = read(1025, "0400000000010001"+id("-qB5040-")); v.V4 != 4 || v.Since != 1003*3600+7 {
		t.Fatalf("%+v", v)
	}
	if v = read(1027, "0400000000010001"+id("-qB5040-")); v.V4 != 1 || v.V6 != 0 || v.Countries[0] != (share{"CN", 1}) || len(v.Clients) != 1 {
		t.Fatalf("%+v", v)
	}
	// Hours that an older version saved have announces only
	a.hours[1027%24].Networks, a.hours[1025%24].Networks = nil, nil
	if s := a.sum(1027); s.Samples != 2 || s.Networks != nil {
		t.Fatalf("%+v", s)
	}
}

// What it takes at most: more networks than there will be, from everywhere
func TestNetworksStaySmall(t *testing.T) {
	a := &audienceSampler{}
	h := &tally{}
	names := []string{}
	for name := range clientNames {
		names = append(names, name)
	}
	for i := 0; i < 400000; i++ {
		a.addNetwork(h, 1, uint64(i), country{'A' + byte(i%8), 'A' + byte(i%25)}, names[i%len(names)])
	}
	data, err := json.Marshal(h.Networks)
	if err != nil || len(data) > 8<<20 {
		t.Fatal(len(data), err)
	}
}
