//go:build linux || darwin

package main

import (
	"bytes"
	"os"
	"path/filepath"
	"reflect"
	"testing"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

func graphicsFixture(t *testing.T, question any) []byte {
	t.Helper()
	doc := map[string]any{"CacheUUID": "preserve-id", "CacheVersion": "24C101", "CacheData": []byte{0, 1, 255},
		"CacheExtra": map[string]any{"unknown": []any{"retained", uint64(123)}, graphicsQuestion: question}}
	b, err := plist.Marshal(doc, plist.BinaryFormat)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func graphicsFixtureRoot(t *testing.T, raw []byte) (string, string) {
	t.Helper()
	root := t.TempDir()
	path := filepath.Join(root, graphicsCacheParent, graphicsCacheName)
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, raw, 0600); err != nil {
		t.Fatal(err)
	}
	return root, path
}

func TestGraphicsCapsPreservesCacheAndMetadata(t *testing.T) {
	raw := graphicsFixture(t, map[string]any{"universal-buffer-compression": true, "universal-lossy-buffer-compression": true, "other-graphics": true})
	root, path := graphicsFixtureRoot(t, raw)
	f, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	attrs := map[string][]byte{"user.idroid.owner": {1, 2, 3, 4}, "user.idroid.mode": {0x24, 0x81}, "user.empty": {}}
	for k, v := range attrs {
		if err := unix.Fsetxattr(int(f.Fd()), k, v, 0); err != nil {
			t.Fatal(err)
		}
	}
	f.Close()
	if err := os.Chmod(path, 0400); err != nil {
		t.Fatal(err)
	}
	var original unix.Stat_t
	if err := unix.Stat(path, &original); err != nil {
		t.Fatal(err)
	}
	changed, err := correctGraphicsCaps(root)
	if err != nil || !changed {
		t.Fatalf("changed=%v err=%v", changed, err)
	}
	got, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var doc, expected map[string]any
	plist.Unmarshal(got, &doc)
	plist.Unmarshal(raw, &expected)
	q := expected["CacheExtra"].(map[string]any)[graphicsQuestion].(map[string]any)
	q["universal-buffer-compression"], q["universal-lossy-buffer-compression"] = false, false
	if !reflect.DeepEqual(doc, expected) {
		t.Fatal("unrelated cached answers changed")
	}
	backup := filepath.Join(filepath.Dir(path), graphicsBackupName)
	b, err := os.ReadFile(backup)
	if err != nil || !bytes.Equal(b, raw) {
		t.Fatalf("backup bytes differ: %v", err)
	}
	for _, name := range []string{path, backup} {
		file, st, _, err := func() (*os.File, unix.Stat_t, []byte, error) {
			d, err := graphicsDirectory(root)
			if err != nil {
				return nil, unix.Stat_t{}, nil, err
			}
			defer unix.Close(d)
			return graphicsRead(d, filepath.Base(name))
		}()
		if err != nil {
			t.Fatal(err)
		}
		gotAttrs, err := graphicsAttrs(int(file.Fd()))
		file.Close()
		if err != nil || !reflect.DeepEqual(gotAttrs, attrs) {
			t.Fatalf("attributes not retained: %v %v", gotAttrs, err)
		}
		if st.Uid != original.Uid || st.Gid != original.Gid {
			t.Fatal("Linux ownership changed")
		}
		if st.Mode&07777 != 0400 {
			t.Fatalf("mode %#o", st.Mode)
		}
	}
	after, _ := os.Stat(path)
	changed, err = correctGraphicsCaps(root)
	final, _ := os.Stat(path)
	if err != nil || changed || !os.SameFile(after, final) {
		t.Fatalf("idempotence: %v %v", changed, err)
	}
	if b, _ := os.ReadFile(backup); !bytes.Equal(b, raw) {
		t.Fatal("first backup overwritten")
	}
}

func TestGraphicsCapsMissingAndMalformed(t *testing.T) {
	if changed, err := correctGraphicsCaps(t.TempDir()); err != nil || changed {
		t.Fatalf("missing cache %v %v", changed, err)
	}
	for _, value := range []any{"not-a-dict", map[string]any{"universal-buffer-compression": uint64(1)}, map[string]any{"universal-buffer-compression": true, "universal-lossy-buffer-compression": "bad"}} {
		raw := graphicsFixture(t, value)
		root, path := graphicsFixtureRoot(t, raw)
		if changed, err := correctGraphicsCaps(root); err == nil || changed {
			t.Fatalf("accepted malformed %v", value)
		}
		if got, _ := os.ReadFile(path); !bytes.Equal(got, raw) {
			t.Fatal("malformed cache replaced")
		}
		if _, err := os.Lstat(filepath.Join(filepath.Dir(path), graphicsBackupName)); !os.IsNotExist(err) {
			t.Fatal("malformed cache created backup")
		}
	}
	for _, raw := range [][]byte{[]byte("truncated bplist00"), graphicsFixture(t, map[string]any{"unrelated": true})} {
		root, path := graphicsFixtureRoot(t, raw)
		changed, err := correctGraphicsCaps(root)
		if bytes.HasPrefix(raw, []byte("truncated")) && err == nil {
			t.Fatal("accepted corrupt plist")
		}
		if changed {
			t.Fatal("changed absent capability")
		}
		if got, _ := os.ReadFile(path); !bytes.Equal(got, raw) {
			t.Fatal("no-op rewrote bytes")
		}
	}
}

func TestGraphicsCapsRejectsLinksAndRacedSource(t *testing.T) {
	raw := graphicsFixture(t, map[string]any{"universal-buffer-compression": true})
	for _, target := range []string{"cache", "parent", "backup"} {
		root, path := graphicsFixtureRoot(t, raw)
		outside := t.TempDir()
		outsideFile := filepath.Join(outside, graphicsCacheName)
		if err := os.WriteFile(outsideFile, raw, 0600); err != nil {
			t.Fatal(err)
		}
		switch target {
		case "cache":
			os.Remove(path)
			os.Symlink(outsideFile, path)
		case "parent":
			os.RemoveAll(filepath.Dir(path))
			os.Symlink(outside, filepath.Dir(path))
		case "backup":
			os.Symlink(outsideFile, filepath.Join(filepath.Dir(path), graphicsBackupName))
		}
		if changed, err := correctGraphicsCaps(root); err == nil || changed {
			t.Fatalf("followed %s link: %v", target, err)
		}
		if b, _ := os.ReadFile(outsideFile); !bytes.Equal(b, raw) {
			t.Fatal("modified link target")
		}
	}
	root, path := graphicsFixtureRoot(t, raw)
	dir, err := graphicsDirectory(root)
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Close(dir)
	f, st, b, err := graphicsRead(dir, graphicsCacheName)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	if err := os.WriteFile(path, []byte("concurrent update"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := graphicsUnchanged(dir, st, b); err == nil {
		t.Fatal("accepted in-place byte change")
	}
	os.Remove(path)
	os.WriteFile(path, raw, 0600)
	if err := graphicsUnchanged(dir, st, b); err == nil {
		t.Fatal("accepted replaced inode")
	}
}
