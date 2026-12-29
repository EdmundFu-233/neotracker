package main

import (
	"bytes"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"
)

func TestState(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state")
	now := time.Unix(500*3600+60, 0)
	hour := now.Unix() / 3600
	a := &audienceSampler{places: places{v4: ranges{from: []uint64{0}, in: []country{{'N', 'L'}}}}}
	samples := "0 9 1\n0400000000c63364 2d7142343633302d\n"
	if err := a.read(strings.NewReader(samples), now.Unix()); err != nil {
		t.Fatal(err)
	}
	d := &dashboard{points: []point{{uint64(now.Unix() - 90000), 1}, {uint64(now.Unix() - 60), 2, 3, 4, 5, 6}}}
	if err := d.save(path, a, &limitSampler{}); err != nil {
		t.Fatal(err)
	}
	if info, err := os.Stat(path); err != nil || info.Mode().Perm() != 0o600 {
		t.Fatal(info, err)
	}

	d2, a2 := &dashboard{}, &audienceSampler{}
	if err := d2.load(path, a2, &limitSampler{}, now); err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(a2.sum(hour), a.sum(hour)) || a2.sum(hour).Countries[0] != (share{"NL", 1}) || a2.sum(hour).Clients[0].Name != "qBittorrent" {
		t.Fatalf("%+v", a2.sum(hour))
	}
	if since := a2.sum(hour).Since; since != now.Unix() {
		t.Fatal(since)
	}
	a2.hours[hour%24].From = 0 // as an older version saved it
	if since := a2.sum(hour).Since; since != hour*3600 {
		t.Fatal(since)
	}
	// What is older than a day goes, and samples are not counted again
	d2.publish(now.Unix(), nil)
	if !reflect.DeepEqual(d2.state.History[24], d.points[1:]) {
		t.Fatal(d2.state.History)
	}
	if err := a2.read(strings.NewReader(samples), now.Unix()); err != nil || a2.sum(hour).Samples != 1 {
		t.Fatal(err, a2.sum(hour))
	}

	if err := d2.load(path+"-missing", a2, &limitSampler{}, now); err != nil {
		t.Fatal(err)
	}
	good, _ := os.ReadFile(path)
	for _, bad := range [][]byte{nil, good[:len(good)/2], []byte(`{"Hours":[{"Hour":500}]}`), []byte(`{"Points":[[5],[4]]}`),
		bytes.Replace(good, []byte(`"NL"`), []byte(`"<b>"`), 1)} {
		os.WriteFile(path, bad, 0o600)
		d3, a3 := &dashboard{}, &audienceSampler{}
		if d3.load(path, a3, &limitSampler{}, now) == nil || d3.points != nil || a3.seen != nil {
			t.Fatalf("accepted %q", bad)
		}
	}
	os.WriteFile(path, good, 0o600)
	if d2.load(path, a2, &limitSampler{}, now.Add(-24*time.Hour)) == nil {
		t.Fatal("accepted samples from the future")
	}
}
