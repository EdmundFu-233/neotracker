package main

import (
	"encoding/json"
	"errors"
	"io/fs"
	"log"
	"os"
	"time"
)

// What an updated dashboard goes on with. Only sums and
// sketches, no networks or addresses.
type saved struct {
	Points []point
	Hours  [24]tally
	Seen   map[string]uint64 // announces per tracker thread that were looked at
	Key    []byte            `json:",omitempty"`
	Limits *limitSampler     `json:",omitempty"`
}

func (d *dashboard) save(path string, a *audienceSampler, l *limitSampler) error {
	data, err := json.Marshal(saved{d.points, a.hours, a.seen, a.key, l})
	if err != nil {
		return err
	}
	if err = os.WriteFile(path+".new", data, 0o600); err != nil {
		return err
	}
	return os.Rename(path+".new", path)
}

func (d *dashboard) load(path string, a *audienceSampler, l *limitSampler, now time.Time) error {
	data, err := os.ReadFile(path)
	if errors.Is(err, fs.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	var v saved
	if err = json.Unmarshal(data, &v); err != nil {
		return err
	}
	last := uint64(0)
	for _, p := range v.Points {
		if p[0] < last || p[0] > uint64(now.Unix()) {
			return errors.New("samples are out of order or from the future")
		}
		last = p[0]
	}
	for i, t := range v.Hours {
		if t.Hour != 0 && (t.Hour%24 != int64(i) || t.Hour > now.Unix()/3600 || t.Countries == nil || t.Clients == nil) {
			return errors.New("announces are counted for the wrong hour")
		}
		if n := t.Networks; n != nil && (n.Countries == nil || n.Clients == nil || len(v.Key) == 0) {
			return errors.New("networks are incomplete")
		}
	}
	if v.Limits != nil {
		l.At, l.Last, l.Hours = v.Limits.At, v.Limits.Last, v.Limits.Hours
	}
	d.points, a.hours, a.seen, a.key = v.Points, v.Hours, v.Seen, v.Key
	log.Printf("%s: %d samples", path, len(v.Points))
	return nil
}
