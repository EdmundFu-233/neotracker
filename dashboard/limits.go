package main

import (
	"errors"
	"log"
	"time"
)

// What Amazon EC2 allows an instance, as its network card (ENA) reports it.
// These limits are enforced outside of the machine, so its kernel knows
// nothing of the packets they cost.
type limits struct {
	Since    int64             // Unix seconds, when the oldest hour in Recent was first sampled
	Recent   map[string]uint64 // packets queued or dropped in the last 24 hours, by limit
	Total    map[string]uint64 // since the driver was loaded, usually at boot
	Free     *uint64           `json:",omitempty"` // connections that can still be tracked
	FreeLow  uint64            // the least and most of them in the last 24 hours
	FreeHigh uint64
}

// The names of the driver, and those that are published
var limitNames = map[string]string{
	"bw_in_allowance_exceeded":     "In",
	"bw_out_allowance_exceeded":    "Out",
	"pps_allowance_exceeded":       "Packets",
	"conntrack_allowance_exceeded": "Conntrack",
	"linklocal_allowance_exceeded": "LinkLocal",
}

type limitHour struct {
	Hour      int64
	From      int64 // Unix seconds of its first sample, 0 in files of older versions
	Exceeded  map[string]uint64
	Known     bool // whether the next two are
	Low, High uint64
}

// The exported part is saved
type limitSampler struct {
	At    int64 // Unix seconds of the last sample
	Last  map[string]uint64
	Hours [24]limitHour

	read     func() (map[string]uint64, error)
	required bool // complain if there are none
}

func (l *limitSampler) sample(now time.Time) *limits {
	all, err := l.read()
	total := map[string]uint64{}
	for name, short := range limitNames {
		if n, ok := all[name]; ok {
			total[short] = n
		}
	}
	if err == nil && len(total) == 0 {
		err = errors.New("not the network card of an EC2 instance, or an old driver")
	}
	if err != nil {
		if l.required {
			log.Print("EC2 network limits: ", err)
			l.required = false // once will do
		}
		return nil
	}

	hour := now.Unix() / 3600
	h := &l.Hours[hour%24]
	if h.Hour != hour || h.Exceeded == nil {
		*h = limitHour{Hour: hour, From: now.Unix(), Exceeded: map[string]uint64{}}
	}
	// Nobody knows when it happened if the dashboard was not there for long
	if now.Unix()-l.At > 3600 {
		l.Last = nil
	}
	l.At = now.Unix()
	for name, n := range total {
		if last, ok := l.Last[name]; ok && last <= n {
			h.Exceeded[name] += n - last
		} else if ok { // counts from zero again
			h.Exceeded[name] += n
		}
	}
	l.Last = total

	v := &limits{Recent: map[string]uint64{}, Total: total}
	if free, ok := all["conntrack_allowance_available"]; ok {
		v.Free = &free
		if !h.Known || free < h.Low {
			h.Low = free
		}
		h.Known, h.High = true, max(h.High, free)
	}
	known := false
	for i := range l.Hours {
		h := &l.Hours[i]
		if h.Exceeded == nil || h.Hour <= hour-24 || h.Hour > hour {
			continue
		}
		if start := max(h.From, h.Hour*3600); v.Since == 0 || start < v.Since {
			v.Since = start
		}
		for name, n := range h.Exceeded {
			v.Recent[name] += n
		}
		if h.Known {
			if !known || h.Low < v.FreeLow {
				v.FreeLow = h.Low
			}
			known = true
			v.FreeHigh = max(v.FreeHigh, h.High)
		}
	}
	return v
}
