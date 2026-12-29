package main

import (
	"bytes"
	"errors"
	"runtime"
	"syscall"
	"unsafe"
)

// What "ethtool -S" shows of a network card. Reading it takes no privileges.
// See linux/ethtool.h for the numbers and structures.
func cardStatistics(name string) (map[string]uint64, error) {
	const (
		siocethtool = 0x8946
		getDriver   = 0x03
		getStrings  = 0x1b
		getStats    = 0x1d
		stringSet   = 1 // ETH_SS_STATS
		stringSize  = 32
	)
	fd, err := syscall.Socket(syscall.AF_INET, syscall.SOCK_DGRAM|syscall.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, err
	}
	defer syscall.Close(fd)
	ask := func(data unsafe.Pointer) error {
		request := struct {
			name [16]byte
			data unsafe.Pointer
			_    [16]byte
		}{data: data}
		copy(request.name[:15], name)
		_, _, errno := syscall.Syscall(syscall.SYS_IOCTL, uintptr(fd), siocethtool, uintptr(unsafe.Pointer(&request)))
		runtime.KeepAlive(data)
		if errno != 0 {
			return errno
		}
		return nil
	}

	driver := struct {
		command  uint32
		_        [5 * 32]byte
		_        [12]byte
		_, stats uint32
		_        [3]uint32
	}{command: getDriver}
	if err = ask(unsafe.Pointer(&driver)); err != nil {
		return nil, err
	}
	n := int(driver.stats)
	if n == 0 || n > 1<<16 {
		return nil, errors.New("no statistics")
	}
	// The kernel writes as many as there are by then, which may be more if
	// somebody adds queues to the card at this moment
	room := 2*n + 1024
	names := make([]uint32, 3+room*stringSize/4)
	names[0], names[1], names[2] = getStrings, stringSet, uint32(n)
	if err = ask(unsafe.Pointer(&names[0])); err != nil {
		return nil, err
	}
	values := make([]uint64, 1+room)
	header := (*[2]uint32)(unsafe.Pointer(&values[0]))
	header[0], header[1] = getStats, uint32(n)
	if err = ask(unsafe.Pointer(&values[0])); err != nil {
		return nil, err
	}
	if names[2] != uint32(n) || header[1] != uint32(n) {
		return nil, errors.New("statistics changed while they were read")
	}
	text := unsafe.Slice((*byte)(unsafe.Pointer(&names[3])), n*stringSize)
	found := make(map[string]uint64, n)
	for i := 0; i < n; i++ {
		label, _, _ := bytes.Cut(text[i*stringSize:(i+1)*stringSize], []byte{0})
		found[string(label)] = values[1+i]
	}
	return found, nil
}
