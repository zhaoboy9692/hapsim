package manager

import (
	"bufio"
	"io"
	"os"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

// AsyncLogBus decouples engine stdout/stderr draining from terminal printing and control-plane
// log inspection. Producers NEVER block on slow terminal I/O: if the channel fills up under
// burst logging, excess lines are counted atomically in Dropped instead of backpressuring
// the ArkTS/Previewer engine.
type AsyncLogBus struct {
	prefix      string
	quiet       bool
	rawLogs     bool
	out         io.Writer
	ch          chan string
	done        chan struct{}
	ring        []string
	ringCap     int
	ringHead    int
	ringLen     int
	mu          sync.RWMutex
	tsSec       atomic.Int64
	tsCache     atomic.Value
	burstSec    atomic.Int64
	burstNormal atomic.Uint64
	burstPrio   atomic.Uint64
	burstSuppr  atomic.Uint64
	rateLimited atomic.Uint64
	dropped     atomic.Uint64
	filtered    atomic.Uint64
	total       atomic.Uint64
	closed      atomic.Bool
}

const (
	burstNormalPerSecCap   = 300
	burstPriorityPerSecCap = 200
)

// NewAsyncLogBus creates a non-blocking async log dispatcher with bounded ring buffer.
// Set HAPSIM_VERBOSE_LOG=1 in environment to force full unfiltered logging (same as --raw-logs).
func NewAsyncLogBus(prefix string, quiet, rawLogs bool, out io.Writer, ringCap int) *AsyncLogBus {
	if out == nil {
		out = os.Stderr
	}
	if ringCap <= 0 {
		ringCap = 2048
	}
	if !rawLogs && os.Getenv("HAPSIM_VERBOSE_LOG") == "1" {
		rawLogs = true
	}
	b := &AsyncLogBus{
		prefix:  prefix,
		quiet:   quiet,
		rawLogs: rawLogs,
		out:     out,
		ch:      make(chan string, 4096),
		done:    make(chan struct{}),
		ring:    make([]string, ringCap),
		ringCap: ringCap,
	}
	go b.loop()
	return b
}

// IsNoisyRSLog returns true for high-frequency low-value RenderService / ArkUI / framework
// debug spam lines that otherwise flood pipes and stall the Previewer process.
// Never suppresses Crash/SIGSEGV/Throw error/[hapsim-]/JSAPP diagnostic lines.
func IsNoisyRSLog(msg string) bool {
	return strings.Contains(msg, "D C01406/OHOS::RS:") ||
		strings.Contains(msg, "RSRenderNode::apply modifiers") ||
		strings.Contains(msg, "apply legacy property failed") ||
		strings.Contains(msg, "RSRenderNodeDrawableAdapter::OnGenerate") ||
		strings.Contains(msg, "RSRenderNode::InitRenderParams failed") ||
		strings.Contains(msg, "D C01408/Text: findParagraph") ||
		strings.Contains(msg, "D C0391d/AceMouse: [mouse_style.cpp") ||
		strings.Contains(msg, "D C03f00/ArkCompiler: [gc]") ||
		strings.Contains(msg, "[debugger] JSPtHooks: LoadModule") ||
		strings.Contains(msg, "AceRepeat: FrameCount returns") ||
		strings.Contains(msg, "[native_safe_async_work.cpp(") ||
		strings.Contains(msg, "napi_call_threadsafe_function:15 is full") ||
		strings.Contains(msg, "OH_AR_OnWriteDataV3 copy mute buffer") ||
		strings.Contains(msg, "D C01304/Simulator: [ability_stage_context.cpp")
}

// IsImportantLog returns true for E/W/F/Crash/SIGSEGV/Throw error/[hapsim diagnostic lines
// that receive a dedicated priority burst quota so ordinary I/D log floods cannot starve them.
func IsImportantLog(msg string) bool {
	if strings.HasPrefix(msg, "E ") || strings.HasPrefix(msg, "W ") || strings.HasPrefix(msg, "F ") {
		return true
	}
	return strings.Contains(msg, " E C") ||
		strings.Contains(msg, " W C") ||
		strings.Contains(msg, " F C") ||
		strings.Contains(msg, "Crash") ||
		strings.Contains(msg, "CRASH") ||
		strings.Contains(msg, "SIGSEGV") ||
		strings.Contains(msg, "SIGABRT") ||
		strings.Contains(msg, "SIGBUS") ||
		strings.Contains(msg, "FATAL") ||
		strings.Contains(msg, "Throw error") ||
		strings.Contains(msg, "[hapsim")
}

// Emit enqueues a log line without ever blocking the caller.
func (b *AsyncLogBus) Emit(raw string) {
	if b == nil || b.closed.Load() {
		return
	}
	b.total.Add(1)
	if !b.rawLogs && IsNoisyRSLog(raw) {
		b.filtered.Add(1)
		return
	}

	nowSec := time.Now().Unix()
	var supprNotice string
	if !b.rawLogs {
		prevSec := b.burstSec.Load()
		if prevSec != nowSec {
			if b.burstSec.CompareAndSwap(prevSec, nowSec) {
				prevSuppr := b.burstSuppr.Swap(0)
				b.burstNormal.Store(0)
				b.burstPrio.Store(0)
				if prevSuppr > 0 {
					supprNotice = "[hapsim] suppressed " + strconvItoa(prevSuppr) + " burst log lines in last 1s (set HAPSIM_VERBOSE_LOG=1 or --raw-logs for full output)"
				}
			}
		}
		if IsImportantLog(raw) {
			if b.burstPrio.Add(1) > burstPriorityPerSecCap {
				b.burstSuppr.Add(1)
				b.rateLimited.Add(1)
				return
			}
		} else {
			if b.burstNormal.Add(1) > burstNormalPerSecCap {
				b.burstSuppr.Add(1)
				b.rateLimited.Add(1)
				return
			}
		}
	}

	var ts string
	if b.tsSec.Load() == nowSec {
		if v, ok := b.tsCache.Load().(string); ok {
			ts = v
		}
	}
	if ts == "" {
		ts = time.Unix(nowSec, 0).Format("15:04:05")
		b.tsCache.Store(ts)
		b.tsSec.Store(nowSec)
	}

	if supprNotice != "" {
		b.recordAndSend("[" + ts + "] [" + b.prefix + "] " + supprNotice)
	}
	b.recordAndSend("[" + ts + "] [" + b.prefix + "] " + raw)
}

func (b *AsyncLogBus) recordAndSend(line string) {
	// Record into bounded ring buffer for `ctl logs`
	b.mu.Lock()
	b.ring[b.ringHead] = line
	b.ringHead = (b.ringHead + 1) % b.ringCap
	if b.ringLen < b.ringCap {
		b.ringLen++
	}
	b.mu.Unlock()

	if b.quiet {
		return
	}
	select {
	case b.ch <- line:
	default:
		b.dropped.Add(1)
	}
}

func strconvItoa(n uint64) string {
	if n == 0 {
		return "0"
	}
	var buf [20]byte
	i := len(buf)
	for n > 0 {
		i--
		buf[i] = byte('0' + n%10)
		n /= 10
	}
	return string(buf[i:])
}

// DrainReader continuously consumes an io.Reader (child stdout/stderr) into the async bus.
// Uses bounded ReadSlice so oversized lines (>64KB) never abort the drain loop or backpressure the pipe.
func (b *AsyncLogBus) DrainReader(r io.Reader) {
	if r == nil {
		return
	}
	br := bufio.NewReaderSize(r, 64*1024)
	for {
		line, err := br.ReadSlice('\n')
		if len(line) > 0 {
			txt := strings.TrimRight(string(line), "\r\n")
			if txt != "" {
				if err == bufio.ErrBufferFull {
					txt += " ... [truncated]"
				}
				b.Emit(txt)
			}
		}
		if err == bufio.ErrBufferFull {
			// Discard remainder of the oversized line without blocking or allocating.
			for err == bufio.ErrBufferFull {
				_, err = br.ReadSlice('\n')
			}
		}
		if err != nil {
			if err == io.EOF {
				return
			}
			return
		}
	}
}

func (b *AsyncLogBus) loop() {
	defer close(b.done)
	bw := bufio.NewWriterSize(b.out, 64*1024)
	ticker := time.NewTicker(40 * time.Millisecond)
	defer ticker.Stop()
	for {
		select {
		case line, ok := <-b.ch:
			if !ok {
				_ = bw.Flush()
				return
			}
			_, _ = bw.WriteString(line)
			_ = bw.WriteByte('\n')
			// Batch drain any immediately available lines to minimize syscalls
			for i := 0; i < 256; i++ {
				select {
				case next, ok2 := <-b.ch:
					if !ok2 {
						_ = bw.Flush()
						return
					}
					_, _ = bw.WriteString(next)
					_ = bw.WriteByte('\n')
				default:
					goto flushed
				}
			}
		flushed:
			_ = bw.Flush()
		case <-ticker.C:
			_ = bw.Flush()
		}
	}
}

// Tail returns up to limit most recent buffered log lines.
func (b *AsyncLogBus) Tail(limit int) []string {
	if b == nil {
		return nil
	}
	b.mu.RLock()
	defer b.mu.RUnlock()
	if b.ringLen == 0 {
		return nil
	}
	n := b.ringLen
	if limit > 0 && limit < n {
		n = limit
	}
	out := make([]string, n)
	start := (b.ringHead - n + b.ringCap) % b.ringCap
	for i := 0; i < n; i++ {
		out[i] = b.ring[(start+i)%b.ringCap]
	}
	return out
}

// Clear resets the ring buffer.
func (b *AsyncLogBus) Clear() {
	if b == nil {
		return
	}
	b.mu.Lock()
	b.ringHead = 0
	b.ringLen = 0
	b.mu.Unlock()
}

// Stats returns (total, filteredRS, droppedOrRateLimited) counters.
func (b *AsyncLogBus) Stats() (uint64, uint64, uint64) {
	if b == nil {
		return 0, 0, 0
	}
	return b.total.Load(), b.filtered.Load(), b.dropped.Load() + b.rateLimited.Load()
}

// Close flushes pending lines and terminates the background printer goroutine (bounded at 100ms
// so a stalled/unconsumed stderr pipe in a parent harness can never block clean exit).
func (b *AsyncLogBus) Close() {
	if b == nil || !b.closed.CompareAndSwap(false, true) {
		return
	}
	close(b.ch)
	select {
	case <-b.done:
	case <-time.After(100 * time.Millisecond):
	}
}
