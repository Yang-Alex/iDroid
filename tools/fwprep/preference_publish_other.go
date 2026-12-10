//go:build !linux

package main

import "os"

func publishPreferenceFile(temporary, destination string) error {
	return os.Link(temporary, destination)
}
