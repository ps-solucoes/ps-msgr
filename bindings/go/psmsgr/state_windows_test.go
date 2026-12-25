// SPDX-License-Identifier: Apache-2.0

package psmsgr_test

import (
	"context"
	"errors"
	"io/fs"
	"os"
	"path/filepath"
	"strconv"
	"syscall"
	"testing"
	"time"

	"github.com/ps-solucoes/ps-msgr/bindings/go/psmsgr"
)

// The C errno values that the library returns on Windows, as Go's own.
func TestErrnos(t *testing.T) {
	want := map[syscall.Errno]struct {
		errno syscall.Errno
		is    error // as documented for Error.Unwrap
	}{
		2:   {syscall.ENOENT, fs.ErrNotExist},
		7:   {syscall.E2BIG, nil},
		8:   {syscall.ENOEXEC, nil},
		9:   {syscall.EBADF, nil},
		10:  {syscall.ECHILD, nil},
		11:  {syscall.EAGAIN, nil},
		12:  {syscall.ENOMEM, nil},
		13:  {syscall.EACCES, fs.ErrPermission},
		17:  {syscall.EEXIST, fs.ErrExist},
		18:  {syscall.EXDEV, nil},
		22:  {syscall.EINVAL, nil},
		24:  {syscall.EMFILE, nil},
		28:  {syscall.ENOSPC, nil},
		32:  {syscall.EPIPE, nil},
		41:  {syscall.ENOTEMPTY, fs.ErrExist},
		42:  {syscall.EILSEQ, nil},
		114: {syscall.ELOOP, nil},
	}
	if len(psmsgr.Errnos) != len(want) {
		t.Errorf("%d errnos translated, want %d", len(psmsgr.Errnos), len(want))
	}
	for c, w := range want {
		err := error(&psmsgr.Error{Op: "x", Code: psmsgr.ErrSys, Errno: psmsgr.Errnos[c]})
		if !errors.Is(err, w.errno) {
			t.Errorf("errno %d: %v, want %v", c, err, w.errno)
		}
		for _, is := range []error{fs.ErrNotExist, fs.ErrPermission, fs.ErrExist} {
			if errors.Is(err, is) != (is == w.is) {
				t.Errorf("errno %d: errors.Is(%v, %v) is %v", c, err, is, errors.Is(err, is))
			}
		}
	}
}

// Failing calls with each errno that a test can provoke; ENOENT and ELOOP
// from a symbolic link are in state_test.go.
func TestSystemErrorsWindows(t *testing.T) {
	c := newChannel(t)
	check := func(err error, errno syscall.Errno, text string) {
		t.Helper()
		if e := wantCode(t, err, psmsgr.ErrSys); e.Errno != errno || e.Error() != text {
			t.Errorf("errno %#x, %q; want %#x, %q", int(e.Errno), e.Error(), int(errno), text)
		}
	}

	// Another program's handle that does not share deletion.
	c.writer(8, psmsgr.WriterOptions{}).Close()
	path := must[*uint16](t)(syscall.UTF16PtrFromString(c.dataPath()))
	h := must[syscall.Handle](t)(syscall.CreateFile(path, syscall.GENERIC_READ,
		syscall.FILE_SHARE_READ|syscall.FILE_SHARE_WRITE, nil, syscall.OPEN_EXISTING, 0, 0))
	_, err := psmsgr.Unlink(chanName, c.dir)
	syscall.CloseHandle(h)
	check(err, syscall.EACCES, `psmsgr: unlink "chan": permission denied`)
	if !errors.Is(err, fs.ErrPermission) {
		t.Errorf("errors.Is(%v, fs.ErrPermission) is false", err)
	}
	if !must[bool](t)(psmsgr.Unlink(chanName, c.dir)) {
		t.Fatal("Unlink returned false")
	}

	// A directory in place of the channel file.
	if err := os.Mkdir(c.dataPath(), 0o755); err != nil {
		t.Fatal(err)
	}
	r := c.reader()
	_, _, err = r.Peek()
	check(err, syscall.ELOOP, `psmsgr: peek "chan": too many levels of symbolic links`)
	_, err = r.Wait(context.Background(), 0, time.Second)
	check(err, syscall.ELOOP, `psmsgr: wait "chan": too many levels of symbolic links`)

	// A directory that no Windows path can name.
	_, err = psmsgr.OpenWriter(chanName, 8, &psmsgr.WriterOptions{Dir: filepath.Join(c.dir, "a<b")})
	check(err, syscall.EINVAL, `psmsgr: open writer "chan": invalid argument`)
}

// Windows has no default directory, and the error says so. Any other ErrInval
// keeps the library's text.
func TestDirectoryIsRequired(t *testing.T) {
	calls := map[string]func(name, dir string) error{
		"open writer": func(name, dir string) error {
			_, err := psmsgr.OpenWriter(name, 8, &psmsgr.WriterOptions{Dir: dir})
			return err
		},
		"open reader": func(name, dir string) error { _, err := psmsgr.OpenReader(name, dir); return err },
		"unlink":      func(name, dir string) error { _, err := psmsgr.Unlink(name, dir); return err },
	}
	check := func(op, name, dir, text string) {
		t.Helper()
		e := wantCode(t, calls[op](name, dir), psmsgr.ErrInval)
		if want := "psmsgr: " + op + " " + strconv.Quote(name) + ": " + text; e.Error() != want {
			t.Errorf("message %q, want %q", e.Error(), want)
		}
	}
	for op := range calls {
		t.Setenv("PSMSGR_DIR", "")
		check(op, chanName, "", "no channel directory (set PSMSGR_DIR or pass a directory)")
		check(op, chanName, "invalid UTF-8 \xff", "invalid argument")
		t.Setenv("PSMSGR_DIR", t.TempDir())
		check(op, "bad name", "", "invalid argument")
	}
}
