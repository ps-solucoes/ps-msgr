// SPDX-License-Identifier: Apache-2.0

package psmsgr

// #include <errno.h>
// #ifndef _UCRT
// #error "psmsgr needs a MinGW compiler for the UCRT, such as llvm-mingw (ucrt) or MSYS2's ucrt64: this one is for msvcrt.dll"
// #endif
import "C"

import "syscall"

// libraryFile is what the executable loads.
const libraryFile = "psmsgr-1.dll"

// errnos translates the C errno values: on Windows a syscall.Errno is a
// Win32 code or a value that Go made up for a POSIX name. The library
// returns what the UCRT's _dosmaperr does, and ELOOP (c-api.md).
var errnos = map[syscall.Errno]syscall.Errno{
	C.ENOENT:    syscall.ENOENT,
	C.E2BIG:     syscall.E2BIG,
	C.ENOEXEC:   syscall.ENOEXEC,
	C.EBADF:     syscall.EBADF,
	C.ECHILD:    syscall.ECHILD,
	C.EAGAIN:    syscall.EAGAIN,
	C.ENOMEM:    syscall.ENOMEM,
	C.EACCES:    syscall.EACCES,
	C.EEXIST:    syscall.EEXIST,
	C.EXDEV:     syscall.EXDEV,
	C.EINVAL:    syscall.EINVAL,
	C.EMFILE:    syscall.EMFILE,
	C.ENOSPC:    syscall.ENOSPC,
	C.EPIPE:     syscall.EPIPE,
	C.ENOTEMPTY: syscall.ENOTEMPTY,
	C.EILSEQ:    syscall.EILSEQ,
	C.ELOOP:     syscall.ELOOP,
}

// goErrno returns package syscall's value for the C errno e.
func goErrno(e syscall.Errno) syscall.Errno { return errnos[e] }
