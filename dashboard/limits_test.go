package main

import (
	"encoding/json"
	"errors"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"
)

func TestLimits(t *testing.T) {
	card := map[string]uint64{"tx_timeout": 9, "queue_0_tx_cnt": 5, "bw_in_allowance_exceeded": 0, "bw_out_allowance_exceeded": 7,
		"pps_allowance_exceeded": 100, "conntrack_allowance_exceeded": 0, "linklocal_allowance_exceeded": 0, "conntrack_allowance_available": 76955}
	var broken error
	l := &limitSampler{read: func() (map[string]uint64, error) { return card, broken }}
	hour := int64(500)
	at := func(hours int64) time.Time { return time.Unix((hour+hours)*3600+60, 0) }
	later := func(l *limitSampler, hours int64) *limits { // while the dashboard keeps running
		for t := time.Unix(l.At, 0); t.Before(at(hours)); t = t.Add(10 * time.Minute) {
			l.sample(t)
		}
		return l.sample(at(hours))
	}

	// What happened before the first sample is part of the total only
	v := l.sample(at(0))
	if *v.Free != 76955 || v.Total["Out"] != 7 || v.Total["Packets"] != 100 || len(v.Total) != 5 || v.Recent["Packets"] != 0 || v.Since != hour*3600+60 {
		t.Fatalf("%+v", v)
	}
	card["pps_allowance_exceeded"], card["conntrack_allowance_available"] = 130, 0
	l.sample(at(1))
	card["conntrack_allowance_available"] = 70000
	v = l.sample(at(2))
	if v.Recent["Packets"] != 30 || v.Recent["Out"] != 0 || v.FreeLow != 0 || v.FreeHigh != 76955 || *v.Free != 70000 {
		t.Fatalf("%+v", v)
	}

	// Kept when the dashboard is updated, and not counted twice
	path := filepath.Join(t.TempDir(), "state")
	d := &dashboard{}
	if err := d.save(path, &audienceSampler{}, l); err != nil {
		t.Fatal(err)
	}
	l2 := &limitSampler{read: l.read}
	if err := d.load(path, &audienceSampler{}, l2, at(2)); err != nil {
		t.Fatal(err)
	}
	card["pps_allowance_exceeded"] = 131
	if v = l2.sample(at(2)); v.Recent["Packets"] != 31 || v.FreeLow != 0 || !reflect.DeepEqual(l2.Last, v.Total) {
		t.Fatalf("%+v", v)
	}
	// The machine was started again
	card["pps_allowance_exceeded"] = 4
	if v = l2.sample(at(3)); v.Recent["Packets"] != 35 || v.Total["Packets"] != 4 {
		t.Fatalf("%+v", v)
	}
	// 24 hours after the 30, and after the dip
	if v = later(l2, 25); v.Recent["Packets"] != 5 || v.FreeLow != 70000 || v.Since != (hour+2)*3600+60 {
		t.Fatalf("%+v", v)
	}

	// What happened while nobody looked may be older than a day
	card["pps_allowance_exceeded"] += 1000000
	if v = l2.sample(at(28)); v.Recent["Packets"] != 0 || v.Total["Packets"] != 1000004 {
		t.Fatalf("%+v", v)
	}

	// Older drivers do not know how many connections are free
	delete(card, "conntrack_allowance_available")
	v = l2.sample(at(100))
	if data, _ := json.Marshal(v); v.Free != nil || strings.Contains(string(data), `"Free"`) {
		t.Fatal(string(data))
	}

	broken = errors.New("no such card")
	if l2.sample(at(100)) != nil {
		t.Fatal("limits out of nothing")
	}
	card, broken = map[string]uint64{"rx_queue_0_packets": 1}, nil
	if l2.sample(at(100)) != nil {
		t.Fatal("limits of another card")
	}
}
