//go:build darwin

package main

import "golang.org/x/sys/unix"

func publishGraphicsBackup(dir int, temporary, destination string) error {
	return unix.Linkat(dir, temporary, dir, destination, 0)
}
