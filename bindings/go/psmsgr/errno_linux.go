// SPDX-License-Identifier: Apache-2.0

package psmsgr

import "syscall"

// libraryFile is what the executable loads.
const libraryFile = "libpsmsgr.so.1"

// goErrno returns package syscall's value for the C errno e: the same.
func goErrno(e syscall.Errno) syscall.Errno { return e }
