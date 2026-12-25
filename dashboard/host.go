package main

import (
	"bufio"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"time"
)

// What Linux says about the machine. Anything that cannot be read is left out,
// which on other systems is nearly everything. Host name, addresses and
// interface names are never collected.
type host struct {
	Kernel       string              `json:",omitempty"`
	CPU          string              `json:",omitempty"`
	Cores        int                 `json:",omitempty"`
	Load         []float64           `json:",omitempty"`
	MemTotal     uint64              `json:",omitempty"` // bytes
	MemAvailable uint64              `json:",omitempty"`
	Usage        *cpuUsage           `json:",omitempty"`
	PerCPU       []cpuUsage          `json:",omitempty"`
	Net          *netRates           `json:",omitempty"`
	Counters     map[string]uint64   `json:",omitempty"` // since boot
	Sysctl       map[string][]uint64 `json:",omitempty"`
}

// Percent of the time between two samples
type cpuUsage struct{ Busy, Softirq, IOWait, Steal float64 }

// Per second, on the interface the default route points at
type netRates struct{ RxPackets, TxPackets, RxBits, TxBits float64 }

type hostSampler struct {
	proc string // "/proc", except in tests
	at   time.Time
	cpus [][]uint64
	net  []uint64
}

func (h *hostSampler) read(name string) string {
	data, _ := os.ReadFile(filepath.Join(h.proc, name))
	return string(data)
}

func numbers(fields []string) []uint64 {
	list := make([]uint64, len(fields))
	for i, f := range fields {
		list[i], _ = strconv.ParseUint(f, 10, 64)
	}
	return list
}

func usage(before, after []uint64) (u cpuUsage) {
	// user nice system idle iowait irq softirq steal. Guest time is in user already.
	if len(before) < 8 || len(after) < 8 {
		return
	}
	var delta [8]float64
	total := 0.0
	for i := range delta {
		if after[i] > before[i] {
			delta[i] = float64(after[i] - before[i])
		}
		total += delta[i]
	}
	if total == 0 {
		return
	}
	return cpuUsage{100 * (total - delta[3] - delta[4]) / total, 100 * delta[6] / total, 100 * delta[4] / total, 100 * delta[7] / total}
}

func (h *hostSampler) defaultInterface() string {
	for _, line := range strings.Split(h.read("net/route"), "\n") {
		if f := strings.Fields(line); len(f) > 7 && f[1] == "00000000" && f[7] == "00000000" {
			return f[0]
		}
	}
	for _, line := range strings.Split(h.read("net/ipv6_route"), "\n") {
		if f := strings.Fields(line); len(f) > 9 && f[1] == "00" && f[9] != "lo" && strings.Trim(f[0], "0") == "" {
			return f[9]
		}
	}
	return ""
}

func (h *hostSampler) sample(now time.Time) *host {
	stat := h.read("stat")
	if stat == "" {
		return nil
	}
	v := &host{Kernel: strings.TrimSpace(h.read("sys/kernel/osrelease")), Counters: map[string]uint64{}, Sysctl: map[string][]uint64{}}
	seconds := now.Sub(h.at).Seconds()

	var cpus [][]uint64
	for _, line := range strings.Split(stat, "\n") {
		if f := strings.Fields(line); len(f) > 8 && strings.HasPrefix(f[0], "cpu") {
			cpus = append(cpus, numbers(f[1:]))
		}
	}
	if v.Cores = len(cpus) - 1; v.Cores < 1 {
		v.Cores = runtime.NumCPU()
	}
	if len(cpus) > 1 && len(cpus) == len(h.cpus) {
		all := usage(h.cpus[0], cpus[0])
		v.Usage = &all
		for i := 1; i < len(cpus); i++ {
			v.PerCPU = append(v.PerCPU, usage(h.cpus[i], cpus[i]))
		}
	}
	h.cpus = cpus

	info := bufio.NewScanner(strings.NewReader(h.read("cpuinfo")))
	for v.CPU == "" && info.Scan() {
		// Most ARM kernels have no such line
		if key, value, ok := strings.Cut(info.Text(), ":"); ok && strings.TrimSpace(key) == "model name" {
			v.CPU = strings.TrimSpace(value)
		}
	}
	if f := strings.Fields(h.read("loadavg")); len(f) > 2 {
		for _, s := range f[:3] {
			n, _ := strconv.ParseFloat(s, 64)
			v.Load = append(v.Load, n)
		}
	}
	for _, line := range strings.Split(h.read("meminfo"), "\n") {
		if f := strings.Fields(line); len(f) > 1 {
			n, _ := strconv.ParseUint(f[1], 10, 64)
			switch f[0] {
			case "MemTotal:":
				v.MemTotal = n * 1024
			case "MemAvailable:":
				v.MemAvailable = n * 1024
			}
		}
	}

	var net []uint64
	if name := h.defaultInterface(); name != "" {
		for _, line := range strings.Split(h.read("net/dev"), "\n") {
			key, value, ok := strings.Cut(line, ":")
			if f := strings.Fields(value); ok && strings.TrimSpace(key) == name && len(f) > 9 {
				n := numbers(f)
				net = []uint64{n[1], n[9], n[0] * 8, n[8] * 8}
			}
		}
	}
	if net != nil && h.net != nil && seconds > 0 {
		var rate [4]float64
		for i := range rate {
			if net[i] >= h.net[i] {
				rate[i] = float64(net[i]-h.net[i]) / seconds
			}
		}
		v.Net = &netRates{rate[0], rate[1], rate[2], rate[3]}
	}
	h.net = net

	// IPv4 comes as a line of names and a line of values, IPv6 as pairs. The
	// tracker's sockets serve both, and the kernel counts each apart.
	wanted := map[string]bool{"InErrors": true, "RcvbufErrors": true, "SndbufErrors": true}
	var names []string
	for _, line := range strings.Split(h.read("net/snmp"), "\n") {
		if f := strings.Fields(line); len(f) > 1 && f[0] == "Udp:" {
			if names == nil {
				names = f
				continue
			}
			for i := 1; i < len(f) && i < len(names); i++ {
				if wanted[names[i]] {
					v.Counters["Udp"+names[i]] += numbers(f[i : i+1])[0]
				}
			}
		}
	}
	for _, line := range strings.Split(h.read("net/snmp6"), "\n") {
		if f := strings.Fields(line); len(f) == 2 && strings.HasPrefix(f[0], "Udp6") && wanted[f[0][4:]] {
			v.Counters["Udp"+f[0][4:]] += numbers(f[1:])[0]
		}
	}
	for _, line := range strings.Split(h.read("net/softnet_stat"), "\n") {
		if f := strings.Fields(line); len(f) > 2 {
			dropped, _ := strconv.ParseUint(f[1], 16, 64)
			squeezed, _ := strconv.ParseUint(f[2], 16, 64)
			v.Counters["SoftnetDropped"] += dropped
			v.Counters["SoftnetSqueezed"] += squeezed
		}
	}
	for name, path := range map[string]string{"ConntrackCount": "nf_conntrack_count", "ConntrackMax": "nf_conntrack_max"} {
		if n, err := strconv.ParseUint(strings.TrimSpace(h.read("sys/net/netfilter/"+path)), 10, 64); err == nil {
			v.Counters[name] = n
		}
	}
	// Hexadecimal, one line per CPU below the names. Packets are dropped mostly
	// for want of room in the table.
	names = nil
	for _, line := range strings.Split(h.read("net/stat/nf_conntrack"), "\n") {
		f := strings.Fields(line)
		if names == nil {
			names = f
			continue
		}
		for i := 0; i < len(f) && i < len(names); i++ {
			if n, err := strconv.ParseUint(f[i], 16, 64); err == nil && names[i] == "drop" {
				v.Counters["ConntrackDropped"] += n
			}
		}
	}
	for _, name := range []string{"net.core.rmem_default", "net.core.wmem_default", "net.core.netdev_max_backlog", "net.core.netdev_budget", "net.ipv4.udp_early_demux", "net.ipv4.udp_mem"} {
		if f := strings.Fields(h.read("sys/" + strings.ReplaceAll(name, ".", "/"))); len(f) > 0 {
			v.Sysctl[name] = numbers(f)
		}
	}
	h.at = now
	return v
}
