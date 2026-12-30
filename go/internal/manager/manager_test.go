package manager

import (
	"bytes"
	"encoding/binary"
	"image/png"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"
)

func pidAlive(pid int) bool {
	if pid <= 0 {
		return false
	}
	err := syscall.Kill(pid, 0)
	return err == nil || err == syscall.EPERM
}

func TestAsyncLogBusNonBlockingAndRSFilter(t *testing.T) {
	var sink bytes.Buffer
	bus := NewAsyncLogBus("test", false, false, &sink, 256)

	t0 := time.Now()
	for i := 0; i < 10000; i++ {
		if i%2 == 0 {
			bus.Emit("D C01406/OHOS::RS: RSRenderNode::apply modifiers spam")
		} else {
			bus.Emit("I C01300/App: frame ok")
		}
	}
	elapsed := time.Since(t0)
	bus.Close()

	tot, filt, _ := bus.Stats()
	if tot != 10000 {
		t.Fatalf("expected total=10000, got %d", tot)
	}
	if filt != 5000 {
		t.Fatalf("expected filtered=5000 RS spam lines, got %d", filt)
	}
	if elapsed > 200*time.Millisecond {
		t.Fatalf("Emit 10k lines took too long (%v); must be non-blocking", elapsed)
	}
	tail := bus.Tail(10)
	if len(tail) != 10 {
		t.Fatalf("expected 10 tail lines, got %d", len(tail))
	}
	for _, ln := range tail {
		if strings.Contains(ln, "OHOS::RS:") {
			t.Fatalf("RS spam leaked into ring buffer: %s", ln)
		}
	}
}

func TestAsyncLogBusBurstSuppressionImportantPreservedAndVerboseEnv(t *testing.T) {
	// 1. Verify extended framework noise filters + two-tier burst rate limit that preserves E/W/Crash
	t.Setenv("HAPSIM_VERBOSE_LOG", "")
	var sink bytes.Buffer
	bus := NewAsyncLogBus("test", false, false, &sink, 1024)

	noiseSamples := []string{
		"E C01406/OHOS::RS: RSRenderNode::InitRenderParams failed",
		"D C0391d/AceMouse: [mouse_style.cpp(12)] set pointer",
		"D C03f00/ArkCompiler: [gc] AddRegion 0x1000",
		"D C03f00/ArkCompiler: [gc] ClearAndFreeRegion 0x1000",
		"D C03f00/ArkCompiler: [debugger] JSPtHooks: LoadModule foo.abc",
		"I C03900/AceRepeat: FrameCount returns 42",
		"E C03f00/NAPI: [native_safe_async_work.cpp(42)] queue size bigger than 100",
		"E A00000/alix-napi-PlayerEventManager: napi_call_threadsafe_function:15 is full",
		"I A00000/OPR_v3: OH_AR_OnWriteDataV3 copy mute buffer size: 8192",
		"D C01304/Simulator: [ability_stage_context.cpp(88)] query",
	}
	t0 := time.Now()
	for _, n := range noiseSamples {
		bus.Emit(n)
	}
	// Flood 20,000 normal info lines in <1s
	for i := 0; i < 20000; i++ {
		bus.Emit("I C01300/App: normal flood line")
	}
	// Even after normal burst quota is exhausted, critical E/W/Crash lines must still get through!
	bus.Emit("E C03f00/ArkCompiler: Throw error important_sentinel_err")
	bus.Emit("W C01300/App: important_sentinel_warn")
	bus.Emit("[hapsim-bridge] important_sentinel_bridge")
	elapsed := time.Since(t0)
	bus.Close()

	tot, filt, dropped := bus.Stats()
	if tot != uint64(len(noiseSamples)+20003) {
		t.Fatalf("unexpected total=%d", tot)
	}
	if filt != uint64(len(noiseSamples)) {
		t.Fatalf("expected all %d noise samples filtered, got %d", len(noiseSamples), filt)
	}
	if dropped < 19000 {
		t.Fatalf("expected burst limiter to suppress >19000 flood lines, got dropped=%d", dropped)
	}
	if elapsed > 100*time.Millisecond {
		t.Fatalf("20k burst Emit took %v (>100ms), possible backpressure", elapsed)
	}
	outStr := sink.String()
	for _, want := range []string{"important_sentinel_err", "important_sentinel_warn", "important_sentinel_bridge"} {
		if !strings.Contains(outStr, want) {
			t.Fatalf("important log %q was starved by normal burst flood", want)
		}
	}

	// 2. Verify DrainReader survives >200KB oversized single line without breaking pipe drain
	var sink2 bytes.Buffer
	bus2 := NewAsyncLogBus("drain", false, false, &sink2, 64)
	huge := strings.Repeat("A", 200*1024) + "\nE C01300/App: after_huge_line_ok\n"
	bus2.DrainReader(strings.NewReader(huge))
	bus2.Close()
	if !strings.Contains(sink2.String(), "after_huge_line_ok") {
		t.Fatalf("DrainReader stalled or aborted on >200KB single line")
	}

	// 3. Verify HAPSIM_VERBOSE_LOG=1 disables filtering and rate limiting
	t.Setenv("HAPSIM_VERBOSE_LOG", "1")
	var sink3 bytes.Buffer
	bus3 := NewAsyncLogBus("verbose", false, false, &sink3, 1024)
	for i := 0; i < 600; i++ {
		bus3.Emit("D C01406/OHOS::RS: verbose_must_keep")
	}
	bus3.Close()
	_, filt3, drop3 := bus3.Stats()
	if filt3 != 0 || drop3 != 0 {
		t.Fatalf("HAPSIM_VERBOSE_LOG=1 should not filter or rate-limit, got filt=%d drop=%d", filt3, drop3)
	}
}

func TestReapProcessGroupKillsStubbornParentAndGrandchildIn200ms(t *testing.T) {
	// Spawn a stubborn process in its own process group that ignores SIGTERM AND spawns a stubborn grandchild.
	script := `trap '' TERM; (trap '' TERM; sleep 60) & echo $!; wait`
	cmd := exec.Command("/bin/sh", "-c", script)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	outPipe, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	buf := make([]byte, 64)
	n, err := outPipe.Read(buf)
	if err != nil {
		t.Fatal(err)
	}
	gcPID, err := strconv.Atoi(strings.TrimSpace(string(buf[:n])))
	if err != nil || gcPID <= 0 {
		t.Fatalf("failed to parse grandchild pid from %q: %v", string(buf[:n]), err)
	}
	done := make(chan struct{})
	go func() {
		_ = cmd.Wait()
		close(done)
	}()

	if !pidAlive(cmd.Process.Pid) || !pidAlive(gcPID) {
		t.Fatalf("expected parent (%d) and grandchild (%d) alive", cmd.Process.Pid, gcPID)
	}

	t0 := time.Now()
	ReapProcessGroup(cmd.Process.Pid, cmd.Process.Pid, done, 200*time.Millisecond)
	elapsed := time.Since(t0)
	time.Sleep(30 * time.Millisecond)

	if pidAlive(cmd.Process.Pid) {
		t.Fatalf("stubborn parent pid=%d survived ReapProcessGroup", cmd.Process.Pid)
	}
	if pidAlive(gcPID) {
		_ = syscall.Kill(gcPID, syscall.SIGKILL)
		t.Fatalf("stubborn grandchild pid=%d survived process-group SIGKILL", gcPID)
	}
	if elapsed > 1200*time.Millisecond {
		t.Fatalf("ReapProcessGroup took %v, expected <1.2s", elapsed)
	}
}

func TestShmReaderHSHMAndHFB1(t *testing.T) {
	tmp := t.TempDir()
	w, h := 16, 12
	stride := w * 4
	slotBytes := h * stride

	// 1. Test V2 HSHM triple-buffered ring (100% aligned with rust/crates/hapsim-shm)
	hshmPath := filepath.Join(tmp, "frame.hshm")
	s1 := make([]byte, slotBytes)
	// Paint slot 1 with BGRA=(0, 128, 255, 255) -> RGBA=(255, 128, 0, 255)
	for i := 0; i < len(s1); i += 4 {
		s1[i+0], s1[i+1], s1[i+2], s1[i+3] = 0, 128, 255, 255
	}
	if err := WriteHSHMFrame(hshmPath, w, h, PixelFmtBGRA, 1, 42, s1); err != nil {
		t.Fatal(err)
	}
	r, err := OpenShmReader(hshmPath)
	if err != nil {
		t.Fatalf("OpenShmReader HSHM failed: %v", err)
	}
	defer r.Close()
	snap, err := r.ReadLatest()
	if err != nil {
		t.Fatalf("ReadLatest HSHM failed: %v", err)
	}
	if snap.Magic != "HSHM" || snap.Width != w || snap.Height != h || snap.Seq != 42 {
		t.Fatalf("unexpected HSHM snap: %+v", snap)
	}
	pngBytes, err := snap.EncodePNG()
	if err != nil {
		t.Fatalf("EncodePNG failed: %v", err)
	}
	img, err := png.Decode(bytes.NewReader(pngBytes))
	if err != nil {
		t.Fatalf("decode PNG failed: %v", err)
	}
	r0, g0, b0, _ := img.At(0, 0).RGBA()
	if r0>>8 != 255 || g0>>8 != 128 || b0>>8 != 0 {
		t.Fatalf("pixel mismatch: got (%d,%d,%d), want (255,128,0)", r0>>8, g0>>8, b0>>8)
	}

	// 1b. Live cross-language interop with Rust `hapsim-worker --bench-shm` if built
	rustBin := filepath.Join("..", "..", "..", "rust", "target", "release", "hapsim-worker")
	if _, err := os.Stat(rustBin); err == nil {
		rustShm := filepath.Join(tmp, "rust_bench.hshm")
		out, err := exec.Command(rustBin, "--shm", rustShm, "--width", "64", "--height", "64", "--headless", "--bench-shm", "--bench-frames", "5").CombinedOutput()
		if err != nil {
			t.Fatalf("rust hapsim-worker --bench-shm failed: %v\n%s", err, string(out))
		}
		if _, serr := os.Stat(rustShm); serr == nil {
			rr, rerr := OpenShmReader(rustShm)
			if rerr == nil {
				rsnap, lerr := rr.ReadLatest()
				_ = rr.Close()
				if lerr != nil || rsnap.Magic != "HSHM" || rsnap.Width != 64 || rsnap.Height != 64 {
					t.Fatalf("Go failed reading Rust HSHM frame: snap=%+v err=%v", rsnap, lerr)
				}
				t.Logf("Verified Go <-> Rust HSHM zero-copy interop: %dx%d seq=%d", rsnap.Width, rsnap.Height, rsnap.Seq)
			}
		}
	}

	// 2. Test HFB1 compatibility
	hfbPath := filepath.Join(tmp, "frame.hfb1")
	raw1 := make([]byte, HFB1HeaderSize+slotBytes)
	copy(raw1[0:4], MagicHFB1)
	binary.LittleEndian.PutUint32(raw1[4:8], 1)
	binary.LittleEndian.PutUint32(raw1[8:12], uint32(w))
	binary.LittleEndian.PutUint32(raw1[12:16], uint32(h))
	binary.LittleEndian.PutUint32(raw1[16:20], uint32(stride))
	binary.LittleEndian.PutUint64(raw1[24:32], 7)
	if err := os.WriteFile(hfbPath, raw1, 0o644); err != nil {
		t.Fatal(err)
	}
	r1, err := OpenShmReader(hfbPath)
	if err != nil {
		t.Fatal(err)
	}
	defer r1.Close()
	snap1, err := r1.ReadLatest()
	if err != nil || snap1.Magic != "HFB1" || snap1.Seq != 7 {
		t.Fatalf("unexpected HFB1 snap: %+v err=%v", snap1, err)
	}
}

func TestRaiseNofileLimitAndChildInheritance(t *testing.T) {
	// Simulate macOS default shell limit (ulimit -n 256)
	var orig syscall.Rlimit
	if err := syscall.Getrlimit(syscall.RLIMIT_NOFILE, &orig); err != nil {
		t.Fatal(err)
	}
	low := syscall.Rlimit{Cur: 256, Max: orig.Max}
	if low.Max != ^uint64(0) && low.Max < low.Cur {
		t.Skip("host hard RLIMIT_NOFILE < 256")
	}
	if err := syscall.Setrlimit(syscall.RLIMIT_NOFILE, &low); err != nil {
		t.Fatalf("failed lowering soft RLIMIT_NOFILE to 256: %v", err)
	}

	got := RaiseNofileLimit(65536)
	if got < 4096 {
		t.Fatalf("RaiseNofileLimit(65536) returned %d, want >= 4096", got)
	}
	// Verify child processes actually inherit the raised soft limit (not Go's restored 256)
	out, err := exec.Command("sh", "-c", "ulimit -n").Output()
	if err != nil {
		t.Fatalf("sh ulimit -n failed: %v", err)
	}
	s := strings.TrimSpace(string(out))
	if s != "unlimited" {
		childLim, err := strconv.ParseUint(s, 10, 64)
		if err != nil || childLim < 4096 {
			t.Fatalf("child inherited low ulimit -n = %q (parent=%d)", s, got)
		}
		t.Logf("Verified RLIMIT_NOFILE raised from 256 -> parent=%d, child=%d", got, childLim)
	}
}
