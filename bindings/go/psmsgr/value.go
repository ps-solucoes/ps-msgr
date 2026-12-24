// SPDX-License-Identifier: Apache-2.0

package psmsgr

// #include <psmsgr/psmsgr.h>
import "C"

import (
	"reflect"
	"sync"
	"unsafe"
)

// PublishValue publishes the unsafe.Sizeof(*v) raw bytes of *v and returns
// the generation. T must hold no pointers (no pointer, slice, string, map,
// chan, func or interface fields); declare it with fixed-width fields that
// match the readers' definition, e.g. the C struct. Otherwise it fails with
// ErrInval.
func PublishValue[T any](w *Writer, v *T) (uint32, error) {
	b, err := valueBytes("publish", w.name, v)
	if err != nil {
		return 0, err
	}
	return w.Publish(b)
}

// ReadValue reads the latest value straight into *v, which must hold no
// pointers (see PublishValue). ok is false if there is no value yet. It
// fails with ErrMismatch if the value's length is not unsafe.Sizeof(*v);
// *v may be overwritten then.
func ReadValue[T any](r *Reader, v *T) (_ Info, ok bool, _ error) {
	b, err := valueBytes("read", r.name, v)
	if err != nil {
		return Info{}, false, err
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	if err := r.usable("read"); err != nil {
		return Info{}, false, err
	}
	size := unsafe.Sizeof(*v)
	var ni C.psmsgr_state_info
	rc, errno := r.read(b, &ni)
	switch {
	case rc == C.PSMSGR_OK && uintptr(ni.length) == size:
		return info(&ni, r.takeAttached(&ni)), true, nil
	case rc == C.PSMSGR_E_NODATA:
		return Info{}, false, nil
	case rc == C.PSMSGR_OK || rc == C.PSMSGR_E_TOOSMALL:
		r.pending = r.pending || ni.flags&C.PSMSGR_INFO_ATTACHED != 0
		return Info{}, false, r.mismatch("read", uint32(ni.length), size, reflect.TypeFor[T]().String())
	}
	return Info{}, false, newError("read", r.name, rc, errno)
}

// valueBytes returns the bytes of *v, which must hold no pointers.
func valueBytes[T any](op, channel string, v *T) ([]byte, error) {
	if err := checkPlain[T](op, channel); err != nil {
		return nil, err
	}
	if v == nil {
		return nil, &Error{Op: op, Channel: channel, Code: ErrInval, Msg: "nil value"}
	}
	return unsafe.Slice((*byte)(unsafe.Pointer(v)), unsafe.Sizeof(*v)), nil
}

// plainTypes caches checkPlain's verdict per type.
var plainTypes sync.Map // reflect.Type -> bool

// checkPlain fails unless T is plain data: copying its bytes between
// processes, or writing arbitrary bytes into it, must not create pointers.
func checkPlain[T any](op, channel string) error {
	t := reflect.TypeFor[T]()
	ok, found := plainTypes.Load(t)
	if !found {
		ok, _ = plainTypes.LoadOrStore(t, isPlain(t))
	}
	if ok.(bool) {
		return nil
	}
	return &Error{Op: op, Channel: channel, Code: ErrInval, Msg: t.String() + " holds pointers"}
}

func isPlain(t reflect.Type) bool {
	switch t.Kind() {
	case reflect.Bool,
		reflect.Int, reflect.Int8, reflect.Int16, reflect.Int32, reflect.Int64,
		reflect.Uint, reflect.Uint8, reflect.Uint16, reflect.Uint32, reflect.Uint64, reflect.Uintptr,
		reflect.Float32, reflect.Float64, reflect.Complex64, reflect.Complex128:
		return true
	case reflect.Array:
		return t.Len() == 0 || isPlain(t.Elem())
	case reflect.Struct:
		for i := range t.NumField() {
			if !isPlain(t.Field(i).Type) {
				return false
			}
		}
		return true
	}
	return false
}
