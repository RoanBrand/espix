package syscall

// The way into the kernel: apps/tinygo/syscall.c. The compiler has system call instructions of its own for the chips
// it knows Linux on, and takes over any call of Syscall and its like; tinygo.sh renames those in this package to these.

import _ "unsafe"

//go:linkname espixCall espix_go_syscall
func espixCall(trap, a1, a2, a3, a4, a5, a6 uintptr) uintptr

//go:linkname espixSeek espix_go_seek
func espixSeek(fd int32, offset int64, whence int32) int64

func Espix6(trap, a1, a2, a3, a4, a5, a6 uintptr) (r1, r2 uintptr, err Errno) {
	r := espixCall(trap, a1, a2, a3, a4, a5, a6)
	if int(r) < 0 && int(r) > -4096 {
		return ^uintptr(0), 0, Errno(-int(r))
	}
	return r, 0, 0
}

func Espix3(trap, a1, a2, a3 uintptr) (r1, r2 uintptr, err Errno) {
	return Espix6(trap, a1, a2, a3, 0, 0, 0)
}

func espixNoError(trap, a1, a2, a3 uintptr) (r1, r2 uintptr) {
	return espixCall(trap, a1, a2, a3, 0, 0, 0), 0
}

func seek(fd int, offset int64, whence int) (newoffset int64, err Errno) {
	r := espixSeek(int32(fd), offset, int32(whence))
	if r < 0 {
		return 0, Errno(-r)
	}
	return r, 0
}
