//go:build !linux

package main

import "errors"

func cardStatistics(string) (map[string]uint64, error) {
	return nil, errors.New("only known how to on Linux")
}
