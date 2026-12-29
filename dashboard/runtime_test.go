package main

import (
	"encoding/json"
	"encoding/xml"
	"math"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

const runtimeSample = `<runtime><host>secret-host</host><events>epoll</events>
<timers><announce_interval>1800</announce_interval><peer_timeout>2700</peer_timeout></timers>
<buckets><count>16384</count><empty>16000</empty><largest>3</largest><stalls>4</stalls><stall_ns>9000</stall_ns></buckets>
<cleaner><sweeps>2</sweeps><busy_ns>500</busy_ns></cleaner>
<process><user_us>3000000</user_us><system_us>6000000</system_us></process>
<udp><batch_limit>32</batch_limit><batches>10</batches><handle_ns>40000</handle_ns><send_ns>20000</send_ns>
<batch from="1">6</batch><batch from="2">4</batch><latency below_ns="1024">15</latency><latency below_ns="0">5</latency></udp>
<worker requests="20" busy_ns="60000"/></runtime></stats>`

func parse(t *testing.T, body string, at int64) *stats {
	t.Helper()
	s := &stats{at: time.Unix(at, 0)}
	if err := xml.Unmarshal([]byte(body), s); err != nil {
		t.Fatal(err)
	}
	return s
}

func close(got *float64, want float64) bool { return got != nil && math.Abs(*got-want) < 1e-9 }

func TestRates(t *testing.T) {
	body := strings.Replace(xmlSample, "</stats>", runtimeSample, 1)
	first := parse(t, body, 1000)
	d := dashboard{}
	d.publish(1000, first)
	// Only one sample: averages over the 180 seconds the tracker has been up
	r := d.state.Rates
	if r == nil || r.Seconds != 180 || !close(r.BatchSize, 2) || !close(r.HandleNS, 2000) || !close(r.SendNS, 1000) || math.Abs(r.CPUUser-100*3/180.) > 1e-9 {
		t.Fatalf("%+v", r)
	}

	later := strings.NewReplacer("<uptime>180", "<uptime>190", "<batches>10<", "<batches>20<", "<handle_ns>40000", "<handle_ns>50000",
		">15<", ">25<", "<user_us>3000000", "<user_us>8000000").Replace(body)
	d.publish(1010, parse(t, later, 1010))
	r = d.state.Rates
	if r.Seconds != 10 || !close(r.BatchSize, 1) || !close(r.HandleNS, 1000) || !close(r.SendNS, 0) || r.CPUUser != 50 || r.Latency[0] != 10 || r.Latency[1] != 0 {
		t.Fatalf("%+v", r)
	}

	// Nothing arrived: no averages, rather than a division by zero
	d.publish(1020, parse(t, strings.Replace(later, "<uptime>190", "<uptime>200", 1), 1020))
	if r = d.state.Rates; r.BatchSize != nil || r.HandleNS != nil || r.Datagrams != 0 {
		t.Fatalf("%+v", r)
	}

	// A restarted tracker starts over, instead of having counted backwards
	d.publish(1030, first)
	if r = d.state.Rates; r.Seconds != 180 || !close(r.BatchSize, 2) {
		t.Fatalf("%+v", r)
	}

	// 6 announces and 7 scrapes got through in the first sample, none since
	if !close(r.Rejected, 0) {
		t.Fatalf("%+v", r)
	}
	d.publish(1035, parse(t, strings.NewReplacer("<uptime>180", "<uptime>185", "<announce>6<", "<announce>8<",
		"<scrape>7<", "<scrape>8<", "<udp><connect>", "<udp><missmatch>1</missmatch><connect>").Replace(body), 1035))
	if r = d.state.Rates; !close(r.Rejected, 25) {
		t.Fatalf("%+v", r)
	}
	d.publish(1036, d.state.Stats)
	if r = d.state.Rates; r != nil && r.Rejected != nil {
		t.Fatalf("%+v", r)
	}

	var v map[string]any
	payload := *d.payload.Load()
	if json.Unmarshal(payload, &v) != nil || strings.Contains(string(payload), "secret") {
		t.Fatal(string(payload))
	}

	// An updated tracker counts on, but its process has only used 3 + 6 seconds
	kept := strings.Replace(body, "<process>", "<process><seconds>%</seconds>", 1)
	d.publish(1037, parse(t, strings.Replace(kept, "%", "180", 1), 1037))
	d.publish(1097, parse(t, strings.NewReplacer("%", "50", "<uptime>180", "<uptime>240", "<user_us>3000000", "<user_us>1000000",
		"<batches>10<", "<batches>20<").Replace(kept), 1097))
	if r = d.state.Rates; r.Seconds != 60 || r.CPUUser != 2 || r.CPUSystem != 12 {
		t.Fatalf("%+v", r)
	}

	// Started in the very second of the sample before
	d.publish(1147, parse(t, strings.NewReplacer("%", "50", "<uptime>180", "<uptime>290", "<user_us>3000000", "<user_us>500000",
		"<batches>10<", "<batches>20<").Replace(kept), 1147))
	d.publish(1187, parse(t, strings.NewReplacer("%", "40", "<uptime>180", "<uptime>330", "<user_us>3000000", "<user_us>400000",
		"<batches>10<", "<batches>20<").Replace(kept), 1187))
	if r = d.state.Rates; r.CPUUser != 1 {
		t.Fatalf("%+v", r)
	}

	d.publish(1240, parse(t, xmlSample, 1240)) // a tracker without runtime figures
	if d.state.Rates != nil || d.state.Stats.Runtime != nil {
		t.Fatal("rates out of nothing")
	}
}

func TestHost(t *testing.T) {
	root := t.TempDir()
	write := func(name, body string) {
		path := filepath.Join(root, name)
		os.MkdirAll(filepath.Dir(path), 0o755)
		if err := os.WriteFile(path, []byte(body), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	sampler := &hostSampler{proc: root}
	if sampler.sample(time.Unix(1, 0)) != nil {
		t.Fatal("a host without /proc")
	}

	write("stat", "cpu  100 0 100 800 0 0 0 0 0 0\ncpu0 50 0 50 400 0 0 0 0 0 0\ncpu1 50 0 50 400 0 0 0 0 0 0\nintr 5\n")
	write("cpuinfo", "processor : 0\nmodel name : Example CPU\n")
	write("loadavg", "0.50 0.25 0.10 1/99 1234\n")
	write("meminfo", "MemTotal: 1000 kB\nMemAvailable: 400 kB\n")
	write("sys/kernel/osrelease", "6.12.0\n")
	write("sys/kernel/hostname", "secret-host\n")
	write("sys/net/core/rmem_default", "212992\n")
	write("sys/net/ipv4/udp_mem", "1\t2\t3\n")
	write("net/route", "Iface Destination Gateway Flags RefCnt Use Metric Mask\nsecret0 00000000 0101A8C0 0003 0 0 0 00000000 0 0 0\n")
	write("net/dev", "header\n lo: 9 9 0 0 0 0 0 0 9 9 0 0 0 0 0 0\nsecret0: 1000 10 0 0 0 0 0 0 2000 20 0 0 0 0 0 0\n")
	write("net/snmp", "Udp: InDatagrams InErrors RcvbufErrors SndbufErrors\nUdp: 100 7 5 1\n")
	write("net/snmp6", "Udp6InDatagrams 4\nUdp6RcvbufErrors 2\n")
	write("net/softnet_stat", "00000010 0000000a 00000001\n00000010 00000001 00000002\n")
	v := sampler.sample(time.Unix(100, 0))
	if v.Usage != nil || v.Net != nil || v.CPU != "Example CPU" || v.Cores != 2 || v.MemAvailable != 409600 || v.Load[1] != .25 ||
		v.Counters["UdpRcvbufErrors"] != 7 || v.Counters["SoftnetDropped"] != 11 || v.Counters["SoftnetSqueezed"] != 3 || len(v.Sysctl["net.ipv4.udp_mem"]) != 3 {
		t.Fatalf("%+v", v)
	}
	if _, ok := v.Counters["ConntrackCount"]; ok {
		t.Fatal("conntrack is not loaded")
	}
	if _, ok := v.Counters["ConntrackDropped"]; ok {
		t.Fatal("conntrack is not loaded")
	}
	write("sys/net/netfilter/nf_conntrack_count", "4100\n")
	write("sys/net/netfilter/nf_conntrack_max", "8192\n")
	write("net/stat/nf_conntrack", "entries  clashres insert_failed drop early_drop\n00001004  00000001 00000002 0000000f 00000003\n00001004  00000000 00000000 00000010 00000000\n")

	write("stat", "cpu  150 0 100 830 0 0 10 10 0 0\ncpu0 100 0 50 400 0 0 0 0 0 0\ncpu1 50 0 50 430 0 0 10 10 0 0\n")
	write("net/dev", "secret0: 2000 30 0 0 0 0 0 0 4000 60 0 0 0 0 0 0\n")
	v = sampler.sample(time.Unix(110, 0))
	if v.Usage.Busy != 70 || v.Usage.Softirq != 10 || v.Usage.Steal != 10 || v.PerCPU[0].Busy != 100 || v.PerCPU[1].Busy != 40 {
		t.Fatalf("%+v %+v", v.Usage, v.PerCPU)
	}
	if v.Counters["ConntrackCount"] != 4100 || v.Counters["ConntrackMax"] != 8192 || v.Counters["ConntrackDropped"] != 31 {
		t.Fatalf("%+v", v.Counters)
	}
	if *v.Net != (netRates{2, 4, 800, 1600}) {
		t.Fatalf("%+v", v.Net)
	}
	if data, _ := json.Marshal(v); strings.Contains(string(data), "secret") {
		t.Fatal("the host gave its name away")
	}
}
