// SPDX-License-Identifier: Apache-2.0

package psmsgr_test

import (
	"bufio"
	"context"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"testing"

	"github.com/ps-solucoes/ps-msgr/bindings/go/psmsgr"
)

const chanName = "chan"

// channel is a test's own channel directory.
type channel struct {
	t   *testing.T
	dir string
}

func newChannel(t *testing.T) *channel {
	return &channel{t: t, dir: t.TempDir()}
}

func (c *channel) dataPath() string { return filepath.Join(c.dir, "psmsgr."+chanName+".state") }
func (c *channel) lockPath() string { return filepath.Join(c.dir, "psmsgr."+chanName+".lock") }

// open opens a writer of chanName in the test's directory, closed at the
// end of the test.
func (c *channel) open(capacity uint32, o psmsgr.WriterOptions) (*psmsgr.Writer, error) {
	o.Dir = c.dir
	w, err := psmsgr.OpenWriter(chanName, capacity, &o)
	if err == nil {
		c.t.Cleanup(func() { w.Close() })
	}
	return w, err
}

func (c *channel) writer(capacity uint32, o psmsgr.WriterOptions) *psmsgr.Writer {
	c.t.Helper()
	w, err := c.open(capacity, o)
	if err != nil {
		c.t.Fatal(err)
	}
	return w
}

func (c *channel) reader() *psmsgr.Reader {
	c.t.Helper()
	r, err := psmsgr.OpenReader(chanName, c.dir)
	if err != nil {
		c.t.Fatal(err)
	}
	c.t.Cleanup(func() { r.Close() })
	return r
}

// readerCalls are a Reader's calls but Close, which work on a channel with a
// one-byte value.
var readerCalls = map[string]func(r *psmsgr.Reader) error{
	"Read":        func(r *psmsgr.Reader) error { _, _, _, err := r.Read(nil); return err },
	"ReadValue":   func(r *psmsgr.Reader) error { _, _, err := psmsgr.ReadValue(r, new(byte)); return err },
	"Peek":        func(r *psmsgr.Reader) error { _, _, err := r.Peek(); return err },
	"Describe":    func(r *psmsgr.Reader) error { _, _, err := r.Describe(); return err },
	"Wait":        func(r *psmsgr.Reader) error { _, err := r.Wait(context.Background(), 0, 0); return err },
	"WriterAlive": func(r *psmsgr.Reader) error { _, err := r.WriterAlive(); return err },
	"WaitChan":    func(r *psmsgr.Reader) error { return (<-r.WaitChan(context.Background(), 0, 0)).Err },
}

// genAfter is the generation n publishes after gen: a new channel starts at
// a random one, and 0 is skipped on wrap.
func genAfter(gen uint32, n int) uint32 {
	for range n {
		gen++
		if gen == 0 {
			gen = 1
		}
	}
	return gen
}

// fileAt identifies the file at path now, for os.SameFile.
func fileAt(t *testing.T, path string) os.FileInfo {
	t.Helper()
	st := must[os.FileInfo](t)(os.Stat(path))
	// Windows looks the file's ID up at the first comparison: here, before
	// another file takes the path.
	if !os.SameFile(st, st) {
		t.Fatalf("%s: no file ID", path)
	}
	return st
}

func must[T any](t *testing.T) func(T, error) T {
	return func(v T, err error) T {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
		return v
	}
}

// ok unwraps a (value, ok, err) result that must have a value.
func ok[T any](t *testing.T) func(T, bool, error) T {
	return func(v T, ok bool, err error) T {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
		if !ok {
			t.Fatal("no value")
		}
		return v
	}
}

// none checks a (value, ok, err) result without a value.
func none[T any](t *testing.T) func(T, bool, error) {
	return func(v T, ok bool, err error) {
		t.Helper()
		if err != nil {
			t.Fatal(err)
		}
		if ok {
			t.Fatalf("unexpected value %+v", v)
		}
	}
}

// wantCode checks that err is an *psmsgr.Error with code.
func wantCode(t *testing.T, err error, code psmsgr.Code) *psmsgr.Error {
	t.Helper()
	e, isErr := err.(*psmsgr.Error)
	if !isErr {
		t.Fatalf("got %v (%T), want an *Error with code %d", err, err, code)
	}
	if e.Code != code {
		t.Fatalf("got code %d (%v), want %d", e.Code, e, code)
	}
	return e
}

// motorStatus is the C struct motor_status of the documentation. The
// explicit padding makes it 24 bytes on 32-bit ARM too, where Go aligns a
// uint64 to 4 bytes but C to 8.
type motorStatus struct {
	Sequence     uint64
	SpeedRpm     float32
	CurrentA     float32
	TemperatureC float32
	_            uint32
}

const motorStatusV1 = 0x0001_0001

// childWriter is a C writer in another process (tests/interop_helper,
// interop/README.md) that publishes a motorStatus per sequence and holds
// the channel until killed.
type childWriter struct {
	cmd   *exec.Cmd
	stdin io.Closer
}

// interopHelper is a run of tests/interop_helper from the build tree. On
// Windows it finds psmsgr-1.dll through PATH.
func interopHelper(t *testing.T, args ...string) *exec.Cmd {
	t.Helper()
	build := os.Getenv("PSMSGR_BUILD_DIR")
	if build == "" {
		t.Skip("PSMSGR_BUILD_DIR is not set, so there is no build tree with tests/interop_helper")
	}
	cmd := exec.Command(filepath.Join(build, "tests", "interop_helper"), args...)
	if runtime.GOOS == "windows" {
		cmd.Env = append(os.Environ(), "PATH="+build+";"+os.Getenv("PATH"))
	}
	return cmd
}

func startChildWriter(t *testing.T, dir string, sequences ...uint64) *childWriter {
	t.Helper()
	args := []string{"write", ".", chanName, "--hold"}
	for _, s := range sequences {
		args = append(args, strconv.FormatUint(s, 10))
	}
	cmd := interopHelper(t, args...)
	// The directory as ".": on Windows the helper takes its arguments in the
	// ANSI code page.
	cmd.Dir = dir
	stdin := must[io.WriteCloser](t)(cmd.StdinPipe())
	stdout := must[io.ReadCloser](t)(cmd.StdoutPipe())
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	c := &childWriter{cmd: cmd, stdin: stdin}
	t.Cleanup(c.kill)
	lines := bufio.NewScanner(stdout)
	next := func() string {
		if !lines.Scan() {
			t.Fatal("interop_helper exited")
		}
		return lines.Text()
	}
	if l := next(); l != `{"opened":true}` {
		t.Fatalf("interop_helper: %s", l)
	}
	for range sequences {
		if l := next(); !strings.HasPrefix(l, `{"generation":`) {
			t.Fatalf("interop_helper: %s", l)
		}
	}
	return c
}

// kill sends SIGKILL (TerminateProcess): the writer lock goes with the
// process, on Windows a moment after it has ended.
func (c *childWriter) kill() {
	if c.cmd.ProcessState == nil {
		c.cmd.Process.Kill()
		c.cmd.Wait()
	}
}
