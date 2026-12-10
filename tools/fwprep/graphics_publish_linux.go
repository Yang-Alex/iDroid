//go:build linux

package main

import "golang.org/x/sys/unix"

func publishGraphicsBackup(dir int, temporary, destination string) error {
	return unix.Renameat2(dir, temporary, dir, destination, unix.RENAME_NOREPLACE)
}
