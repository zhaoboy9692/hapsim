package manager

import "syscall"

// RaiseNofileLimit raises RLIMIT_NOFILE soft limit up to target (default 65536),
// stepping down gracefully when the host kernel cap (e.g. macOS kern.maxfilesperproc
// or OPEN_MAX=10240) is lower.
//
// Calling syscall.Setrlimit explicitly is also essential on Go 1.19+: without an
// explicit Setrlimit call, Go's exec runtime restores the pre-launch soft limit
// (often 256 on macOS) for every spawned child process (hapsim-worker, Previewer, WKWebView).
func RaiseNofileLimit(target uint64) uint64 {
	if target == 0 {
		target = 65536
	}
	var cur syscall.Rlimit
	if err := syscall.Getrlimit(syscall.RLIMIT_NOFILE, &cur); err != nil {
		return 0
	}
	// If already >= target, still issue an explicit Setrlimit with the current value
	// so Go's runtime disables restoring the original low soft limit in child processes.
	if cur.Cur >= target {
		_ = syscall.Setrlimit(syscall.RLIMIT_NOFILE, &cur)
		return cur.Cur
	}

	candidates := []uint64{target, 65536, 32768, 16384, 10240, 4096}
	for _, want := range candidates {
		if want > target {
			continue
		}
		if cur.Max != 0 && cur.Max != ^uint64(0) && want > cur.Max {
			want = cur.Max
		}
		if want <= cur.Cur {
			continue
		}
		next := syscall.Rlimit{Cur: want, Max: cur.Max}
		if next.Max != ^uint64(0) && next.Max < next.Cur {
			next.Max = next.Cur
		}
		if err := syscall.Setrlimit(syscall.RLIMIT_NOFILE, &next); err == nil {
			if err2 := syscall.Getrlimit(syscall.RLIMIT_NOFILE, &cur); err2 == nil {
				return cur.Cur
			}
			return next.Cur
		}
	}
	// Even if raising failed (e.g. hard cap == soft cap), call Setrlimit with cur
	// so child processes keep at least cur.Cur.
	_ = syscall.Setrlimit(syscall.RLIMIT_NOFILE, &cur)
	return cur.Cur
}
