package main

import (
	"crypto/rand"
	"crypto/sha256"
	"encoding/binary"
	"math"
	"math/bits"
	"slices"
)

// The same sample, but every network counts once a day, however often it
// announces. A few servers that announce all the time are half of all announces
// and next to nothing here.
//
// Which networks there were is not kept, only sketches of them (HyperLogLog).
// These can tell how many different ones went in, give or take 1.6%, and take
// up to 8 KiB each, no matter how many that were.
type reach struct {
	Since     int64   // Unix seconds, may be later than for the announces
	V4, V6    uint64  // networks: /24 and /48
	Countries []share `json:",omitempty"`
	Known     uint64  // networks with a country
	Places    int
	Clients   []share `json:",omitempty"` // a network counts for every client it has
}

type hourOfNetworks struct {
	From      int64
	V4, V6    sketch
	Countries map[country]sketch
	Clients   map[string]sketch
}

// A sketch splits what it is given into 4096 parts by hash, and keeps for each
// the longest run of zeros the rest of a hash began with. Sorted, the part in
// the upper 12 bits and the run plus one in the lower 4.
type sketch []uint16

const (
	sketchParts = 1 << 12
	longestRun  = 15
)

func (s *sketch) add(hash uint64) {
	part := uint16(hash >> 52)
	entry := part<<4 | uint16(min(bits.LeadingZeros64(hash<<12)+1, longestRun))
	i, _ := slices.BinarySearch(*s, part<<4)
	if i < len(*s) && (*s)[i]>>4 == part {
		(*s)[i] = max((*s)[i], entry)
	} else {
		*s = slices.Insert(*s, i, entry)
	}
}

type merged [sketchParts]uint8

func (m *merged) add(s sketch) {
	for _, entry := range s {
		m[entry>>4] = max(m[entry>>4], uint8(entry&15))
	}
}

// Otmar Ertl, "New cardinality estimation algorithms for HyperLogLog
// sketches", algorithm 6. Good for any number, without corrections.
func (m *merged) count() uint64 {
	var having [longestRun + 1]float64
	for _, run := range m {
		having[run]++
	}
	z := 0.0
	if x := 1 - having[longestRun]/sketchParts; x > 0 && x < 1 {
		y, last := 1.0, -1.0
		for z = 1 - x; z != last; {
			last, x, y = z, math.Sqrt(x), y/2
			z -= (1 - x) * (1 - x) * y
		}
		z *= sketchParts / 3.0
	}
	for run := longestRun - 1; run > 0; run-- {
		z = (z + having[run]) / 2
	}
	x := having[0] / sketchParts
	if x == 1 {
		return 0
	}
	sum := x
	for y, last := 1.0, -1.0; sum != last; y *= 2 {
		last, x = sum, x*x
		sum += x * y
	}
	z += sketchParts * sum
	return uint64(math.Round(sketchParts * sketchParts / (2 * math.Ln2 * z)))
}

// The key keeps others from choosing networks that count more than once
func (a *audienceSampler) hashNetwork(net uint64) uint64 {
	if len(a.key) == 0 {
		a.key = make([]byte, 16)
		if _, err := rand.Read(a.key); err != nil {
			panic(err)
		}
	}
	sum := sha256.Sum256(binary.BigEndian.AppendUint64(slices.Clone(a.key), net))
	return binary.BigEndian.Uint64(sum[:])
}

func (a *audienceSampler) addNetwork(t *tally, now int64, net uint64, where country, client string) {
	n := t.Networks
	if n == nil {
		n = &hourOfNetworks{From: now, Countries: map[country]sketch{}, Clients: map[string]sketch{}}
		t.Networks = n
	}
	hash := a.hashNetwork(net)
	if net>>56 == 6 {
		n.V6.add(hash)
	} else {
		n.V4.add(hash)
	}
	if where != (country{}) {
		s := n.Countries[where]
		s.add(hash)
		n.Countries[where] = s
	}
	if client != "" {
		s := n.Clients[client]
		s.add(hash)
		n.Clients[client] = s
	}
}

func (a *audienceSampler) sumNetworks(hour int64) *reach {
	var v4, v6 merged
	countries, clients := map[string]*merged{}, map[string]*merged{}
	put := func(to map[string]*merged, name string, s sketch) {
		if to[name] == nil {
			to[name] = &merged{}
		}
		to[name].add(s)
	}
	v := &reach{}
	for i := range a.hours {
		n := a.hours[i].Networks
		if n == nil || a.hours[i].Hour <= hour-24 {
			continue
		}
		if v.Since == 0 || n.From < v.Since {
			v.Since = n.From
		}
		v4.add(n.V4)
		v6.add(n.V6)
		for c, s := range n.Countries {
			put(countries, string(c[:]), s)
		}
		for c, s := range n.Clients {
			put(clients, c, s)
		}
	}
	if v.Since == 0 {
		return nil
	}
	count := func(all map[string]*merged) (map[string]uint64, uint64) {
		counts, sum := map[string]uint64{}, uint64(0)
		for name, m := range all {
			counts[name] = m.count()
			sum += counts[name]
		}
		return counts, sum
	}
	v.V4, v.V6, v.Places = v4.count(), v6.count(), len(countries)
	perCountry, known := count(countries)
	perClient, _ := count(clients)
	v.Countries, v.Known, v.Clients = ranking(perCountry), known, ranking(perClient)
	return v
}
