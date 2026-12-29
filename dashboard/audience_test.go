package main

import (
	"bytes"
	"compress/gzip"
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

const placesSample = `0.0.0.0,0.255.255.255,ZZ
1.0.0.0,1.0.0.255,AU
1.0.1.0,1.0.3.255,CN
1.0.8.0,1.0.8.255,JP
"255.0.0.0","255.255.255.255","US"
2001:db8::,2001:db8:0:ffff:ffff:ffff:ffff:ffff,DE
2001:db8:1::,2001:db8:1:0:7fff:ffff:ffff:ffff,FR
2001:db8:1:0:8000::,2001:db8:1:ffff:ffff:ffff:ffff:ffff,NL
`

func TestPlaces(t *testing.T) {
	var zipped bytes.Buffer
	z := gzip.NewWriter(&zipped)
	z.Write([]byte(placesSample))
	z.Close()
	for _, body := range []string{placesSample, zipped.String()} {
		p, err := readPlaces(strings.NewReader(body))
		if err != nil {
			t.Fatal(err)
		}
		for address, want := range map[uint64]string{0: "", 0x01000000: "AU", 0x010000ff: "AU", 0x01000100: "CN", 0x010003ff: "CN",
			0x01000400: "", 0x01000800: "JP", 0x01000900: "", 0xffffffff: "US"} {
			if got := strings.Trim(string(func() []byte { c := p.v4.find(address); return c[:] }()), "\x00"); got != want {
				t.Errorf("%08x: %q, not %q", address, got, want)
			}
		}
		for address, want := range map[uint64]string{0x20010db7 << 32: "", 0x20010db8 << 32: "DE", 0x20010db80000ffff: "DE",
			0x20010db800010000: "FR", 0x20010db800010001: "NL", 0x20010db800020000: ""} {
			if got := strings.Trim(string(func() []byte { c := p.v6.find(address); return c[:] }()), "\x00"); got != want {
				t.Errorf("%016x: %q, not %q", address, got, want)
			}
		}
	}
	for _, body := range []string{"", "1.0.0.0,1.0.0.255\n", "1.0.0.0,x,AU\n", "2.0.0.0,2.0.0.1,AU\n1.0.0.0,1.0.0.1,AU\n", "1.0.0.0,2001::,AU\n"} {
		if _, err := readPlaces(strings.NewReader(body)); err == nil {
			t.Errorf("accepted %q", body)
		}
	}
}

func ring(id int, total int, samples ...string) string {
	return fmt.Sprintf("%d %d %d\n%s", id, total, len(samples), strings.Join(append(samples, ""), "\n"))
}

func TestAudience(t *testing.T) {
	id := func(s string) string { return fmt.Sprintf("%x", s) }
	cn, jp, de := "0400000000010001 ", "0400000000010008 ", "0600"+"20010db80000 "
	body, status := "", 200
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.WriteHeader(status)
		w.Write([]byte(body))
	}))
	defer srv.Close()
	file := filepath.Join(t.TempDir(), "dbip-country-lite.csv")
	if err := os.WriteFile(file, []byte(placesSample), 0o644); err != nil {
		t.Fatal(err)
	}
	a := &audienceSampler{source: srv.URL, geo: file}
	at := func(hours int) *audience { return a.sample(srv.Client(), time.Unix(int64(hours)*3600+5, 0)) }

	body = ring(0, 3, cn+id("-qB5040-"), cn+id("-LT2090-"), jp+id("<script>")) + ring(1, 1, de+id("-qB4500-"))
	v := at(1000)
	if v.Samples != 4 || v.V6 != 1 || v.Known != 4 || v.Places != 3 || v.Named != 3 || !v.DBIP || v.Since != 1000*3600+5 ||
		v.Countries[0] != (share{"CN", 2}) || v.Clients[0] != (share{"qBittorrent", 2}) || len(v.Clients) != 2 {
		t.Fatalf("%+v", v)
	}
	// Only what is new counts, also if more is new than there was room for
	if v = at(1000); v.Samples != 4 {
		t.Fatalf("%+v", v)
	}
	body = ring(0, 4, cn+id("-LT2090-"), jp+id("<script>"), jp+id("-TR4000-")) + ring(1, 90, de+id("-qB4500-"), de+id("M7-11-0-"))
	if v = at(1001); v.Samples != 7 || v.V6 != 3 || v.Countries[0] != (share{"DE", 3}) {
		t.Fatalf("%+v", v)
	}
	// A restarted tracker, an answer that makes no sense, one that is refused
	body = ring(0, 1, cn+id("-LT2090-"))
	if v = at(1002); v.Samples != 8 {
		t.Fatalf("%+v", v)
	}
	for _, body = range []string{"<stats/>", "0 2 9\n", "0 9 2\nxx\n"} {
		if v = at(1002); v.Samples != 8 {
			t.Fatalf("%q %+v", body, v)
		}
	}
	status = 400
	// An hour later than 24 hours the first one is gone
	if v = at(1024); v.Samples != 4 || v.Since != 1001*3600+5 {
		t.Fatalf("%+v", v)
	}
	if v = at(1026); v != nil {
		t.Fatalf("%+v", v)
	}
	data, _ := json.Marshal(at(1002))
	if strings.Contains(string(data), "script") || strings.Contains(string(data), "010001") {
		t.Fatal(string(data))
	}
}

func TestNotices(t *testing.T) {
	d := dashboard{}
	get := func() *httptest.ResponseRecorder {
		w := httptest.NewRecorder()
		d.ServeHTTP(w, httptest.NewRequest("GET", "/dmca", nil))
		return w
	}
	if get().Code != 404 {
		t.Fatal("a page without an address")
	}
	for _, bad := range []string{"nobody", "A <a@example.org>", "a@example.org?bcc=b@example.org x"} {
		if d.acceptNotices(bad) == nil {
			t.Fatal(bad)
		}
	}
	d.state.Announce = []string{"udp://tracker.example.org:6969/announce"}
	if err := d.acceptNotices("dmca@example.org"); err != nil {
		t.Fatal(err)
	}
	d.publish(1, nil)
	page := get()
	if page.Code != 200 || !strings.Contains(page.Body.String(), `href="mailto:dmca@example.org?subject=`) ||
		!strings.Contains(page.Body.String(), "udp://tracker.example.org") || !strings.Contains(string(*d.payload.Load()), `"DMCA":true`) {
		t.Fatal(page.Body.String())
	}
}
