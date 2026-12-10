package main

import (
	"bytes"
	"os"
	"path/filepath"
	"sync"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestOfflineDictationInventory(t *testing.T) {
	root := t.TempDir()
	path := filepath.Join(root, "private/var/mobile/Library/Preferences/com.apple.assistant.support.plist")
	if err := ensureOfflineDictationInventory(root); err != nil {
		t.Fatal(err)
	}
	initial, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var contents map[string]any
	if _, err := plist.Unmarshal(initial, &contents); err != nil {
		t.Fatal(err)
	}
	inventory, ok := contents["Offline Dictation Status"].(map[string]any)
	if !ok || len(inventory) != 0 || len(contents) != 1 {
		t.Fatalf("unexpected offline model inventory: %#v", contents)
	}
	info, _ := os.Stat(path)
	if info.Mode().Perm() != 0o644 {
		t.Fatalf("mode: %v", info.Mode())
	}
	if err := ensureOfflineDictationInventory(root); err != nil {
		t.Fatal(err)
	}
	if after, _ := os.ReadFile(path); !bytes.Equal(initial, after) {
		t.Fatal("second initialization changed domain")
	}
	existing := []byte("preserve unknown guest preferences verbatim")
	os.WriteFile(path, existing, 0o600)
	if err := ensureOfflineDictationInventory(root); err != nil {
		t.Fatal(err)
	}
	if after, _ := os.ReadFile(path); !bytes.Equal(existing, after) {
		t.Fatal("existing domain overwritten")
	}
	os.Remove(path)
	if err := os.Symlink("missing-target", path); err != nil {
		t.Fatal(err)
	}
	if err := ensureOfflineDictationInventory(root); err != nil {
		t.Fatal(err)
	}
	if target, err := os.Readlink(path); err != nil || target != "missing-target" {
		t.Fatal("dangling guest link overwritten")
	}
	os.Remove(path)
	var wg sync.WaitGroup
	errors := make(chan error, 16)
	for i := 0; i < 16; i++ {
		wg.Add(1)
		go func() { defer wg.Done(); errors <- ensureOfflineDictationInventory(root) }()
	}
	wg.Wait()
	close(errors)
	for err := range errors {
		if err != nil {
			t.Fatal(err)
		}
	}
	if after, _ := os.ReadFile(path); !bytes.Equal(initial, after) {
		t.Fatal("concurrent publication produced different data")
	}
	matches, _ := filepath.Glob(filepath.Join(filepath.Dir(path), ".idroid-offline-*"))
	if len(matches) != 0 {
		t.Fatalf("temporary files remain: %v", matches)
	}
}
