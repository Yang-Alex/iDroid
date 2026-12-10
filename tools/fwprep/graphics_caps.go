//go:build linux || darwin

package main

import (
	"bytes"
	"crypto/rand"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"strings"

	"github.com/blacktop/go-plist"
	"golang.org/x/sys/unix"
)

const graphicsCacheParent = "private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches"
const graphicsCacheName = "com.apple.MobileGestalt.plist"
const graphicsBackupName = graphicsCacheName + ".idroid-graphics-original"
const graphicsQuestion = "AoKnINTLPoKML3ctoP0AZg" // MGCopyAnswer("IOSurfaceFormatDictionary")
const graphicsCacheLimit = 16 << 20

func graphicsCapsCmd(args []string) error {
	f := flag.NewFlagSet("graphics-caps", flag.ContinueOnError)
	root := f.String("root", "", "stopped guest root")
	if err := f.Parse(args); err != nil {
		return err
	}
	if *root == "" || f.NArg() != 0 {
		return errors.New("graphics-caps requires -root DIR")
	}
	changed, err := correctGraphicsCaps(*root)
	if err == nil {
		fmt.Printf("graphics-caps changed=%t\n", changed)
	}
	return err
}

// Only the two unsupported Apple lossless/lossy buffer codecs are removed. Missing
// caches/questions are not invented. Other cached answers and opaque CacheData survive.
func correctedGraphicsCache(raw []byte) ([]byte, bool, error) {
	var doc map[string]any
	if _, err := plist.Unmarshal(raw, &doc); err != nil {
		return nil, false, err
	}
	if doc == nil {
		return nil, false, errors.New("graphics cache is not a dictionary")
	}
	extraValue, found := doc["CacheExtra"]
	if !found {
		return raw, false, nil
	}
	extra, ok := extraValue.(map[string]any)
	if !ok {
		return nil, false, errors.New("graphics CacheExtra is not a dictionary")
	}
	value, found := extra[graphicsQuestion]
	if !found {
		return raw, false, nil
	}
	formats, ok := value.(map[string]any)
	if !ok {
		return nil, false, errors.New("IOSurfaceFormatDictionary is not a dictionary")
	}
	changed := false
	for _, key := range []string{"universal-buffer-compression", "universal-lossy-buffer-compression"} {
		v, found := formats[key]
		if !found {
			continue
		}
		b, ok := v.(bool)
		if !ok {
			return nil, false, fmt.Errorf("graphics capability %s is not boolean", key)
		}
		if b {
			formats[key] = false
			changed = true
		}
	}
	if !changed {
		return raw, false, nil
	}
	out, err := plist.Marshal(doc, plist.BinaryFormat)
	return out, err == nil, err
}

// Each ancestor and final file is opened without following symbolic links. All
// subsequent I/O is relative to the held directory, even if an ancestor is renamed.
func graphicsDirectory(root string) (int, error) {
	fd, err := unix.Open(root, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
	if err != nil {
		return -1, err
	}
	for _, name := range strings.Split(graphicsCacheParent, "/") {
		next, err := unix.Openat(fd, name, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
		unix.Close(fd)
		if err != nil {
			return -1, err
		}
		fd = next
	}
	return fd, nil
}

func graphicsRead(fd int, name string) (*os.File, unix.Stat_t, []byte, error) {
	var st unix.Stat_t
	n, err := unix.Openat(fd, name, unix.O_RDONLY|unix.O_NOFOLLOW|unix.O_NONBLOCK|unix.O_CLOEXEC, 0)
	if err != nil {
		return nil, st, nil, err
	}
	f := os.NewFile(uintptr(n), name)
	if err = unix.Fstat(n, &st); err == nil && (st.Mode&unix.S_IFMT != unix.S_IFREG || st.Size < 0 || st.Size > graphicsCacheLimit) {
		err = errors.New("graphics cache must be a bounded regular file")
	}
	var raw []byte
	if err == nil {
		raw, err = io.ReadAll(io.LimitReader(f, graphicsCacheLimit+1))
	}
	if err == nil && len(raw) > graphicsCacheLimit {
		err = errors.New("graphics cache grew beyond limit")
	}
	if err != nil {
		f.Close()
		return nil, st, nil, err
	}
	return f, st, raw, nil
}

func graphicsAttrs(fd int) (map[string][]byte, error) {
	n, err := unix.Flistxattr(fd, nil)
	if err != nil {
		return nil, err
	}
	names := make([]byte, n)
	if n != 0 {
		n, err = unix.Flistxattr(fd, names)
		if err != nil {
			return nil, err
		}
	}
	attrs := make(map[string][]byte)
	for _, name := range strings.Split(string(names[:n]), "\x00") {
		if !strings.HasPrefix(name, "user.") {
			continue
		}
		size, err := unix.Fgetxattr(fd, name, nil)
		if err != nil {
			return nil, err
		}
		value := make([]byte, size)
		if size != 0 {
			size, err = unix.Fgetxattr(fd, name, value)
			if err != nil {
				return nil, err
			}
		}
		attrs[name] = value[:size]
	}
	return attrs, nil
}

func graphicsTemporary(dir int, raw []byte, st unix.Stat_t, attrs map[string][]byte) (string, error) {
	var token [16]byte
	if _, err := rand.Read(token[:]); err != nil {
		return "", err
	}
	name := fmt.Sprintf(".idroid-graphics-%x.tmp", token)
	fd, err := unix.Openat(dir, name, unix.O_WRONLY|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0600)
	if err != nil {
		return "", err
	}
	f := os.NewFile(uintptr(fd), name)
	ok := false
	defer func() {
		f.Close()
		if !ok {
			unix.Unlinkat(dir, name, 0)
		}
	}()
	if _, err = f.Write(raw); err != nil {
		return "", err
	}
	var fresh unix.Stat_t
	if err = unix.Fstat(fd, &fresh); err != nil {
		return "", err
	}
	if fresh.Uid != st.Uid || fresh.Gid != st.Gid {
		if err = unix.Fchown(fd, int(st.Uid), int(st.Gid)); err != nil {
			return "", err
		}
	}
	for key, value := range attrs {
		if err = unix.Fsetxattr(fd, key, value, 0); err != nil {
			return "", err
		}
	}
	if err = unix.Fchmod(fd, uint32(st.Mode)&07777); err != nil {
		return "", err
	}
	if err = f.Sync(); err != nil {
		return "", err
	}
	if err = f.Close(); err != nil {
		return "", err
	}
	ok = true
	return name, nil
}

func graphicsUnchanged(dir int, original unix.Stat_t, raw []byte) error {
	f, st, now, err := graphicsRead(dir, graphicsCacheName)
	if err != nil {
		return err
	}
	defer f.Close()
	if st.Dev != original.Dev || st.Ino != original.Ino || st.Mode != original.Mode || st.Uid != original.Uid || st.Gid != original.Gid || !bytes.Equal(now, raw) {
		return errors.New("graphics cache changed during preparation")
	}
	return nil
}

func correctGraphicsCaps(root string) (bool, error) {
	dir, err := graphicsDirectory(root)
	if errors.Is(err, unix.ENOENT) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	defer unix.Close(dir)
	f, st, raw, err := graphicsRead(dir, graphicsCacheName)
	if errors.Is(err, unix.ENOENT) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	defer f.Close()
	out, changed, err := correctedGraphicsCache(raw)
	if err != nil || !changed {
		return false, err
	}
	attrs, err := graphicsAttrs(int(f.Fd()))
	if err != nil {
		return false, err
	}
	// Refuse a hostile backup path; an existing regular original remains the first backup.
	var backup unix.Stat_t
	err = unix.Fstatat(dir, graphicsBackupName, &backup, unix.AT_SYMLINK_NOFOLLOW)
	if err == nil && backup.Mode&unix.S_IFMT != unix.S_IFREG {
		return false, errors.New("graphics backup is not regular")
	}
	if err != nil && !errors.Is(err, unix.ENOENT) {
		return false, err
	}
	if errors.Is(err, unix.ENOENT) {
		name, err := graphicsTemporary(dir, raw, st, attrs)
		if err != nil {
			return false, err
		}
		defer unix.Unlinkat(dir, name, 0)
		if err = graphicsUnchanged(dir, st, raw); err != nil {
			return false, err
		}
		if err = publishGraphicsBackup(dir, name, graphicsBackupName); err != nil {
			return false, err
		}
		if err = unix.Fsync(dir); err != nil {
			return false, err
		}
	}
	name, err := graphicsTemporary(dir, out, st, attrs)
	if err != nil {
		return false, err
	}
	defer unix.Unlinkat(dir, name, 0)
	if err = graphicsUnchanged(dir, st, raw); err != nil {
		return false, err
	}
	if err = unix.Renameat(dir, name, dir, graphicsCacheName); err != nil {
		return false, err
	}
	return true, unix.Fsync(dir)
}
