package main

import (
	"net"
	"os/exec"
	"strings"
	"testing"
)

// Against the tool, on machines that have it and a card with statistics
func TestCardStatistics(t *testing.T) {
	if _, err := cardStatistics("no-such-card"); err == nil {
		t.Fatal("statistics of nothing")
	}
	cards, _ := net.Interfaces()
	compared := false
	for _, card := range cards {
		out, err := exec.Command("ethtool", "-S", card.Name).Output()
		if err != nil {
			continue
		}
		found, err := cardStatistics(card.Name)
		if err != nil {
			t.Fatal(card.Name, err)
		}
		names := 0
		for _, line := range strings.Split(string(out), "\n")[1:] {
			if i := strings.LastIndex(line, ":"); i > 0 {
				names++
				if _, ok := found[strings.TrimSpace(line[:i])]; !ok {
					t.Fatalf("%s: %q is missing", card.Name, line)
				}
			}
		}
		if names < len(found) {
			t.Fatalf("%s: %d names, %d found", card.Name, names, len(found))
		}
		compared = true
	}
	if !compared {
		t.Skip("no ethtool, or no card with statistics")
	}
}
