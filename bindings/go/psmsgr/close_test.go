// SPDX-License-Identifier: Apache-2.0

package psmsgr_test

import (
	"errors"
	"testing"
	"time"

	"github.com/ps-solucoes/ps-msgr/bindings/go/psmsgr"
)

// Another goroutine may Close a handle at any moment: the call in progress
// ends normally, and the next one returns ErrClosed. If Close didn't wait,
// it would unmap the channel under the copies, which run back to back.
func TestCloseDuringCalls(t *testing.T) {
	const size = 4 << 20
	value, dst := new([size]byte), make([]byte, 0, size)
	for name, call := range map[string]func(w *psmsgr.Writer, r *psmsgr.Reader) error{
		"Publish":      func(w *psmsgr.Writer, _ *psmsgr.Reader) error { _, err := w.Publish(value[:]); return err },
		"PublishValue": func(w *psmsgr.Writer, _ *psmsgr.Reader) error { _, err := psmsgr.PublishValue(w, value); return err },
		"PublishFunc": func(w *psmsgr.Writer, _ *psmsgr.Reader) error {
			_, err := w.PublishFunc(func(buf []byte) (int, error) { return copy(buf, value[:]), nil })
			return err
		},
		"Read":      func(_ *psmsgr.Writer, r *psmsgr.Reader) error { _, _, _, err := r.Read(dst); return err },
		"ReadValue": func(_ *psmsgr.Writer, r *psmsgr.Reader) error { _, _, err := psmsgr.ReadValue(r, value); return err },
		"Peek":      func(_ *psmsgr.Writer, r *psmsgr.Reader) error { _, _, err := r.Peek(); return err },
		"Describe":  func(_ *psmsgr.Writer, r *psmsgr.Reader) error { _, _, err := r.Describe(); return err },
	} {
		t.Run(name, func(t *testing.T) {
			c := newChannel(t)
			for range 10 {
				w := c.writer(size, psmsgr.WriterOptions{})
				must[uint32](t)(w.Publish(value[:]))
				r := c.reader()
				started, done := make(chan struct{}), make(chan error, 1)
				go func() {
					err := call(w, r)
					close(started)
					for err == nil {
						err = call(w, r)
					}
					done <- err
				}()
				<-started
				r.Close()
				w.Close()
				select {
				case err := <-done:
					if !errors.Is(err, psmsgr.ErrClosed) {
						t.Fatal(err)
					}
				case <-time.After(10 * time.Second):
					t.Fatal("the calls did not end")
				}
			}
		})
	}
}

// A Close while build runs, from build or from another goroutine, returns
// at once. The buffer stays valid until build returns; then the writer
// closes, and nothing is published.
func TestCloseDuringPublishFunc(t *testing.T) {
	c := newChannel(t)
	r := c.reader()
	errBuild := errors.New("build failed")
	for name, closeWriter := range map[string]func(w *psmsgr.Writer){
		"build": func(w *psmsgr.Writer) { w.Close() },
		"another goroutine": func(w *psmsgr.Writer) {
			closed := make(chan struct{})
			go func() { w.Close(); close(closed) }()
			<-closed
		},
	} {
		for want, result := range map[error]error{psmsgr.ErrClosed: nil, errBuild: errBuild} {
			w := c.writer(16, psmsgr.WriterOptions{})
			must[uint32](t)(w.Publish([]byte("last")))
			_, err := w.PublishFunc(func(buf []byte) (int, error) {
				closeWriter(w)
				copy(buf, "sixteen bytes!!!")
				if _, err := w.Publish(nil); !errors.Is(err, psmsgr.ErrClosed) {
					t.Errorf("%s: Publish: %v", name, err)
				}
				_, err := c.open(16, psmsgr.WriterOptions{})
				wantCode(t, err, psmsgr.ErrWriterExists)
				return len(buf), result
			})
			if err != want {
				t.Errorf("%s: PublishFunc: %v, want %v", name, err, want)
			}
			if data, _, _, _ := r.Read(nil); string(data) != "last" {
				t.Errorf("%s: Read: %q", name, data)
			}
			c.writer(16, psmsgr.WriterOptions{}).Close() // the lock is free again
		}
	}
}
