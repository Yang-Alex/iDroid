package main

import (
	"errors"
	"os"
	"path/filepath"

	"github.com/blacktop/go-plist"
)

// An absent inventory returns nil in AFPreferences. AFDictationConnection then
// retries initialization and posts another availability change on every check,
// which Safari observes. An empty dictionary truthfully represents no offline
// models; it does not enable dictation. Existing domains, including links, win.
func ensureOfflineDictationInventory(root string) error {
	path := filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.assistant.support.plist")
	if _, err := os.Lstat(path); err == nil {
		return nil
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	data, err := plist.Marshal(map[string]any{"Offline Dictation Status": map[string]any{}}, plist.BinaryFormat)
	if err != nil {
		return err
	}
	directory := filepath.Dir(path)
	if err := os.MkdirAll(directory, 0o755); err != nil {
		return err
	}
	fresh, err := os.CreateTemp(directory, ".idroid-offline-*.tmp")
	if err != nil {
		return err
	}
	defer os.Remove(fresh.Name())
	if err = fresh.Chmod(0o644); err == nil {
		_, err = fresh.Write(data)
	}
	if err == nil {
		err = fresh.Sync()
	}
	if closeErr := fresh.Close(); err == nil {
		err = closeErr
	}
	if err != nil {
		return err
	}
	// Platform publication refuses to replace any path created since Lstat.
	if err := publishPreferenceFile(fresh.Name(), path); err != nil && !errors.Is(err, os.ErrExist) {
		return err
	}
	if err := os.Remove(fresh.Name()); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	dir, err := os.Open(directory)
	if err != nil {
		return err
	}
	defer dir.Close()
	return dir.Sync()
}
