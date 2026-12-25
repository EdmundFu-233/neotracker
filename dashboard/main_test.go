package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
)

const xmlSample = `<stats><tracker_id>private-id</tracker_id><version>secret</version>
<uptime>180</uptime><torrents><count_iterator>5</count_iterator></torrents>
<peers><count>11</count></peers><seeds><count>7</count></seeds>
<completed><count>0</count></completed><connections>
<tcp><accept>13</accept><announce>2</announce><scrape>3</scrape></tcp>
<udp><connect>5</connect><announce>6</announce><scrape>7</scrape></udp>
</connections><debug>private-debug</debug></stats>`

func TestCollect(t *testing.T) {
	for _, tc := range []struct {
		body   string
		status int
		valid  bool
	}{
		{xmlSample, 200, true},
		{xmlSample, 403, false},
		{"<stats/>", 200, false},
		{strings.Replace(xmlSample, ">11<", ">1<", 1), 200, false},
		{xmlSample + strings.Repeat(" ", 65536), 200, false},
	} {
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			w.WriteHeader(tc.status)
			w.Write([]byte(tc.body))
		}))
		s, err := collect(srv.Client(), srv.URL)
		srv.Close()
		if (err == nil) != tc.valid {
			t.Fatalf("status %d length %d: %v", tc.status, len(tc.body), err)
		}
		if !tc.valid {
			continue
		}
		d := dashboard{}
		d.publish(100000, s)
		d.publish(100060, nil)
		var v snapshot
		body := *d.payload.Load()
		if strings.Contains(string(body), "private") || strings.Contains(string(body), "secret") {
			t.Fatal("unexpected private field")
		}
		if err = json.Unmarshal(body, &v); err != nil {
			t.Fatal(err)
		}
		if v.Online || v.Updated != 100000 || *v.Stats.TCPScrape != 3 || *v.Stats.UDPScrape != 7 || v.History[1][0] != (point{100000, 7, 4, 5, 0, 8}) {
			t.Fatalf("last good sample: %+v", v)
		}
	}
}

func TestHistory(t *testing.T) {
	d := dashboard{}
	for sec := int64(0); sec <= 86410; sec += 10 {
		d.points = append(d.points, point{uint64(sec)})
	}
	d.publish(86410, nil)
	if d.points[0][0] != 10 {
		t.Fatal("expired sample retained")
	}
	for _, hours := range []int{1, 6, 24} {
		series := d.state.History[hours]
		if len(series) > 181 || len(series) < 180 || series[len(series)-1][0] != 86410 || series[0][0] < uint64(86410-hours*3600) {
			t.Fatalf("bad %dh history", hours)
		}
	}
}

func TestRoutes(t *testing.T) {
	d := dashboard{}
	d.publish(123, nil)
	for _, tc := range []struct {
		method, path string
		status       int
	}{
		{"GET", "/", 200}, {"GET", "/app.js", 200}, {"GET", "/api/status", 200},
		{"GET", "/stats?mode=everything", 404}, {"GET", "/main.go", 404}, {"POST", "/api/status", 405},
	} {
		w := httptest.NewRecorder()
		d.ServeHTTP(w, httptest.NewRequest(tc.method, tc.path, nil))
		if w.Code != tc.status || w.Header().Get("Content-Security-Policy") == "" {
			t.Fatal(tc, w.Code)
		}
	}
}

func BenchmarkCachedStatus(b *testing.B) {
	d := dashboard{}
	for sec := int64(0); sec <= 86400; sec += 60 {
		d.points = append(d.points, point{uint64(sec), 700000, 400000, 132000, 242000, 28600000})
	}
	d.publish(86400, nil)
	r := httptest.NewRequest("GET", "/api/status", nil)
	w := httptest.NewRecorder()
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		w.Body.Reset()
		d.ServeHTTP(w, r)
	}
}
