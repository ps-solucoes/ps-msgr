// SPDX-License-Identifier: Apache-2.0

//go:build psmsgr_static

package psmsgr

// libpsmsgr.a needs nothing but libc, and on Windows the system libraries
// of psmsgr.pc's Libs.private, so the executable needs no libpsmsgr. Go 1.26
// and later refuse -l:libpsmsgr.a here.

// #cgo LDFLAGS: -Wl,--push-state -Wl,-Bstatic -lpsmsgr -Wl,--pop-state
// #cgo windows CFLAGS: -DPSMSGR_STATIC
// #cgo windows LDFLAGS: -lbcrypt -lntdll
import "C"
