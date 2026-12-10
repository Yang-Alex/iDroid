//go:build linux

package main

import "golang.org/x/sys/unix"

// Android app sandboxes can forbid hard links even within the app's own data.
// NOREPLACE publishes the complete temporary file without replacing a raced path.
func publishPreferenceFile(temporary, destination string) error {
	return unix.Renameat2(unix.AT_FDCWD, temporary, unix.AT_FDCWD, destination, unix.RENAME_NOREPLACE)
}
