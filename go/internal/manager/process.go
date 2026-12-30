package manager

import (
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"hapsim/internal/hap"
	hr "hapsim/internal/runtime"
)

// LaunchConfig describes one isolated HarmonyOS app worker process.
type LaunchConfig struct {
	Target              string
	Device              string // phone|mate70|pura70|foldable|tablet|WxH[@scale]
	Headless            bool
	Display             string // auto|cocoa|headless|shm|linux-native
	WindowMode          string // front|nofocus|background|minimized|hidden
	FloatOnTop          bool
	Appearance          string // light|dark
	ControlPort         int    // -1 disabled, 0 auto, >0 explicit
	ControlBind         string
	ControlUnix         string
	Engine              string // auto|previewer|builtin
	Backend             string // auto|rust|legacy
	Ability             string
	Slot                string
	Fresh               bool
	Unpack              bool
	FirstShot           string
	ExitAfterFirstFrame bool
	ShmOut              string
	Quiet               bool
	RawLogs             bool
	LogWriter           io.Writer
}

// InstanceStatus captures a point-in-time snapshot of a managed worker process.
type InstanceStatus struct {
	ID          string `json:"id"`
	BundleName  string `json:"bundleName"`
	AppLabel    string `json:"appLabel"`
	Target      string `json:"target"`
	Backend     string `json:"backend"` // rust-worker | legacy-host
	PID         int    `json:"pid"`
	PGID        int    `json:"pgid"`
	ControlPort int    `json:"controlPort"`
	ControlUnix string `json:"controlUnix,omitempty"`
	ShmPath     string `json:"shmPath,omitempty"`
	Slot        string `json:"slot"`
	Alive       bool   `json:"alive"`
	ExitCode    int    `json:"exitCode"`
	CrashSignal string `json:"crashSignal,omitempty"`
	UptimeMs    int64  `json:"uptimeMs"`
	LogsTotal   uint64 `json:"logsTotal"`
	LogsDrop    uint64 `json:"logsDropped"`
	LogsRSFilt  uint64 `json:"logsRSFiltered"`
}

// Instance represents a single isolated HarmonyOS app process group managed by Go.
type Instance struct {
	ID          string
	Bundle      *hap.AppBundle
	Cfg         LaunchConfig
	Backend     string
	ControlPort int
	ControlUnix string
	ShmPath     string
	LogBus      *AsyncLogBus

	cmd       *exec.Cmd
	pid       int
	pgid      int
	startedAt time.Time
	done      chan struct{}

	mu          sync.RWMutex
	exited      bool
	exitCode    int
	crashSignal string
	stopped     atomic.Bool
}

// PID returns the OS process ID of the isolated worker.
func (inst *Instance) PID() int { return inst.pid }

// Alive reports whether the worker process is still running.
func (inst *Instance) Alive() bool {
	select {
	case <-inst.done:
		return false
	default:
		return true
	}
}

// Done returns a channel closed as soon as the worker process exits.
func (inst *Instance) Done() <-chan struct{} { return inst.done }

// Wait blocks until the worker exits and returns its exit code and crash signal (if any).
func (inst *Instance) Wait() (int, string) {
	<-inst.done
	inst.mu.RLock()
	defer inst.mu.RUnlock()
	return inst.exitCode, inst.crashSignal
}

// Status returns a JSON-serializable snapshot of the instance.
func (inst *Instance) Status() InstanceStatus {
	inst.mu.RLock()
	exited := inst.exited
	code := inst.exitCode
	sig := inst.crashSignal
	inst.mu.RUnlock()
	tot, filt, drop := inst.LogBus.Stats()
	bname, label := "", ""
	if inst.Bundle != nil {
		bname = inst.Bundle.BundleName
		label = inst.Bundle.AppLabel
	}
	return InstanceStatus{
		ID:          inst.ID,
		BundleName:  bname,
		AppLabel:    label,
		Target:      inst.Cfg.Target,
		Backend:     inst.Backend,
		PID:         inst.pid,
		PGID:        inst.pgid,
		ControlPort: inst.ControlPort,
		ControlUnix: inst.ControlUnix,
		ShmPath:     inst.ShmPath,
		Slot:        inst.Cfg.Slot,
		Alive:       !exited,
		ExitCode:    code,
		CrashSignal: sig,
		UptimeMs:    time.Since(inst.startedAt).Milliseconds(),
		LogsTotal:   tot,
		LogsDrop:    drop,
		LogsRSFilt:  filt,
	}
}

// Stop terminates the worker and its ENTIRE process group within a bounded deadline
// (fast=true -> 200ms SIGTERM grace then SIGKILL; normal -> 600ms grace then SIGKILL),
// guaranteeing zero ppid=1 orphan Previewer/worker processes.
func (inst *Instance) Stop(fast bool) {
	if inst == nil || !inst.stopped.CompareAndSwap(false, true) {
		return
	}
	if inst.Alive() {
		// Best-effort soft quit over control socket before POSIX signals
		if inst.ControlUnix != "" || inst.ControlPort > 0 {
			softQuitControl(inst.ControlPort, inst.ControlUnix, 150*time.Millisecond)
		}
		grace := 600 * time.Millisecond
		if fast {
			grace = 200 * time.Millisecond
		}
		if inst.Alive() {
			ReapProcessGroup(inst.pid, inst.pgid, inst.done, grace)
		}
	}
	<-inst.done
	if inst.LogBus != nil {
		inst.LogBus.Close()
	}
}

// ReapProcessGroup sends SIGTERM to the entire process group (-pgid), waits up to grace,
// then forcefully kills the entire process group with SIGKILL and waits for full exit.
func ReapProcessGroup(pid, pgid int, done <-chan struct{}, grace time.Duration) {
	if pgid <= 0 {
		pgid = pid
	}
	if pgid > 0 {
		_ = syscall.Kill(-pgid, syscall.SIGTERM)
	} else if pid > 0 {
		_ = syscall.Kill(pid, syscall.SIGTERM)
	}

	if waitWithTimeout(done, grace) {
		return
	}
	if pgid > 0 {
		_ = syscall.Kill(-pgid, syscall.SIGKILL)
	}
	if pid > 0 {
		_ = syscall.Kill(pid, syscall.SIGKILL)
	}
	_ = waitWithTimeout(done, 1200*time.Millisecond)
}

func waitWithTimeout(ch <-chan struct{}, d time.Duration) bool {
	if ch == nil {
		return false
	}
	select {
	case <-ch:
		return true
	case <-time.After(d):
		return false
	}
}

func softQuitControl(port int, unixPath string, timeout time.Duration) {
	var conn net.Conn
	var err error
	if unixPath != "" {
		conn, err = net.DialTimeout("unix", unixPath, timeout)
	} else if port > 0 {
		conn, err = net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", port), timeout)
	}
	if err != nil || conn == nil {
		return
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(timeout))
	_, _ = conn.Write([]byte("quit\n"))
}

// Manager supervises multiple isolated HarmonyOS app worker processes concurrently.
type Manager struct {
	Root      string
	StateDir  string
	mu        sync.RWMutex
	seq       atomic.Uint64
	instances map[string]*Instance
}

// NewManager creates a new multi-process instance manager.
func NewManager(root string) *Manager {
	if root == "" {
		root = hr.RepoRoot()
	}
	return &Manager{
		Root:      root,
		StateDir:  hr.StateDir(root),
		instances: make(map[string]*Instance),
	}
}

// Launch spawns an isolated app worker process (preferring native Rust hapsim-worker when
// available, smoothly falling back to the standalone host engine otherwise).
func (m *Manager) Launch(cfg LaunchConfig) (*Instance, error) {
	if cfg.Target == "" {
		return nil, errors.New("target HAP/HSP/directory path is required")
	}
	bundle, err := hap.ParseBundle(cfg.Target, hap.ParseOptions{VerifyChecksum: false})
	if err != nil {
		return nil, fmt.Errorf("parse target %s: %w", cfg.Target, err)
	}

	if cfg.Device == "" {
		cfg.Device = "phone"
	}
	if cfg.Display == "" {
		cfg.Display = "auto"
	}
	if cfg.WindowMode == "" {
		cfg.WindowMode = "front"
	}
	if cfg.Appearance == "" {
		cfg.Appearance = "light"
	}
	if cfg.ControlBind == "" {
		cfg.ControlBind = "127.0.0.1"
	}
	if cfg.Engine == "" {
		cfg.Engine = "auto"
	}
	if cfg.Backend == "" {
		cfg.Backend = "auto"
	}

	id := fmt.Sprintf("inst-%d", m.seq.Add(1))

	ctlPort := cfg.ControlPort
	if ctlPort == 0 {
		p, perr := PickFreePort()
		if perr != nil {
			return nil, perr
		}
		ctlPort = p
	}

	// Decide worker backend:
	// - "rust": launch native Rust hapsim-worker display/SHM process directly
	// - "legacy" / "auto": launch standalone engine host in an isolated process group
	//   (and when HAPSIM_SHM_PATH is set or Rust worker is explicitly requested, wire HSHM)
	rustBin := hr.FindRustWorker(m.Root)
	useRustDisplayOnly := false
	switch cfg.Backend {
	case "rust":
		if rustBin == "" {
			return nil, errors.New("rust backend requested but rust/target/release/hapsim-worker is not built")
		}
		useRustDisplayOnly = true
	case "legacy":
		useRustDisplayOnly = false
	default: // "auto"
		useRustDisplayOnly = false
	}

	shmPath := cfg.ShmOut
	if shmPath == "" && useRustDisplayOnly {
		shmDir := filepath.Join(m.StateDir, "tmp")
		_ = os.MkdirAll(shmDir, 0o755)
		shmPath = filepath.Join(shmDir, fmt.Sprintf("hapsim-%d-%s.hshm", os.Getpid(), id))
	}

	var cmd *exec.Cmd
	backendName := "standalone-host"
	env := append(os.Environ(),
		fmt.Sprintf("HAPSIM_PARENT_PID=%d", os.Getpid()),
		fmt.Sprintf("HAPSIM_ROOT=%s", m.Root),
		fmt.Sprintf("HAPSIM_STATE_DIR=%s", m.StateDir),
	)
	if shmPath != "" {
		env = append(env, "HAPSIM_SHM_PATH="+shmPath)
	}
	if cfg.Quiet {
		env = append(env, "HAPSIM_QUIET=1")
	}
	if cfg.RawLogs {
		env = append(env, "HAPSIM_RAW_LOGS=1")
	}

	if useRustDisplayOnly {
		backendName = "rust-worker"
		args := []string{
			"--shm", shmPath,
			"--title", fmt.Sprintf("%s — hapsim (%s)", bundle.AppLabel, cfg.Device),
		}
		if cfg.Headless {
			args = append(args, "--headless")
		}
		if cfg.ControlUnix != "" {
			args = append(args, "--control-sock", cfg.ControlUnix)
		}
		winDylib := filepath.Join(m.Root, "native", "window", "libhapsim_window.dylib")
		if _, err := os.Stat(winDylib); err == nil {
			args = append(args, "--window-dylib", winDylib)
		}
		cmd = exec.Command(rustBin, args...)
	} else {
		py := os.Getenv("HAPSIM_PYTHON")
		if py == "" {
			py = "python3"
		}
		args := []string{"-m", "host.runner",
			"--device", cfg.Device,
			"--display", cfg.Display,
			"--window", cfg.WindowMode,
			"--appearance", cfg.Appearance,
			"--engine", cfg.Engine,
		}
		if cfg.Headless {
			args = append(args, "--headless")
		}
		if cfg.FloatOnTop {
			args = append(args, "--float-on-top")
		}
		if ctlPort > 0 {
			args = append(args, "--control", strconv.Itoa(ctlPort), "--control-bind", cfg.ControlBind)
		}
		if cfg.ControlUnix != "" {
			args = append(args, "--control-unix", cfg.ControlUnix)
		}
		if cfg.Ability != "" {
			args = append(args, "--ability", cfg.Ability)
		}
		if cfg.Slot != "" {
			args = append(args, "--slot", cfg.Slot)
		}
		if cfg.Fresh {
			args = append(args, "--fresh")
		}
		if cfg.Unpack {
			args = append(args, "--unpack")
		}
		if cfg.FirstShot != "" {
			args = append(args, "--shot", cfg.FirstShot)
		}
		if cfg.ExitAfterFirstFrame {
			args = append(args, "--exit-after-first-frame")
		}
		if shmPath != "" {
			args = append(args, "--shm-out", shmPath)
		}
		if cfg.Quiet {
			args = append(args, "--quiet")
		}
		if cfg.RawLogs {
			args = append(args, "--raw-logs")
		}
		args = append(args, cfg.Target)
		cmd = exec.Command(py, args...)
		env = append(env, "PYTHONPATH="+m.Root)
	}

	cmd.Dir = m.Root
	cmd.Env = env
	// Dedicated process group so Stop() kills worker + Previewer + any grandchildren in one killpg!
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}

	pr, pw, err := os.Pipe()
	if err != nil {
		return nil, err
	}
	cmd.Stdout = pw
	cmd.Stderr = pw

	if err := cmd.Start(); err != nil {
		_ = pr.Close()
		_ = pw.Close()
		return nil, fmt.Errorf("start %s: %w", backendName, err)
	}
	_ = pw.Close()

	logPrefix := fmt.Sprintf("%s:%s", id, shortBundleTag(bundle.BundleName))
	bus := NewAsyncLogBus(logPrefix, cfg.Quiet, cfg.RawLogs, cfg.LogWriter, 2048)

	inst := &Instance{
		ID:          id,
		Bundle:      bundle,
		Cfg:         cfg,
		Backend:     backendName,
		ControlPort: ctlPort,
		ControlUnix: cfg.ControlUnix,
		ShmPath:     shmPath,
		LogBus:      bus,
		cmd:         cmd,
		pid:         cmd.Process.Pid,
		pgid:        cmd.Process.Pid,
		startedAt:   time.Now(),
		done:        make(chan struct{}),
	}

	m.mu.Lock()
	m.instances[id] = inst
	m.mu.Unlock()

	// Async non-blocking log drain goroutine
	var drainWG sync.WaitGroup
	drainWG.Add(1)
	go func() {
		defer drainWG.Done()
		defer pr.Close()
		bus.DrainReader(pr)
	}()

	// Reaper / crash observer goroutine
	go func() {
		werr := cmd.Wait()
		drainWG.Wait()
		code := 0
		crashSig := ""
		if werr != nil {
			if ee, ok := werr.(*exec.ExitError); ok {
				if ws, ok := ee.Sys().(syscall.WaitStatus); ok {
					if ws.Signaled() {
						crashSig = ws.Signal().String()
						code = 128 + int(ws.Signal())
					} else {
						code = ws.ExitStatus()
					}
				} else {
					code = ee.ExitCode()
				}
			} else {
				code = 1
			}
		}
		inst.mu.Lock()
		inst.exited = true
		inst.exitCode = code
		inst.crashSignal = crashSig
		inst.mu.Unlock()
		close(inst.done)
	}()

	return inst, nil
}

// Get returns a managed instance by ID.
func (m *Manager) Get(id string) (*Instance, bool) {
	m.mu.RLock()
	defer m.mu.RUnlock()
	inst, ok := m.instances[id]
	return inst, ok
}

// List returns status snapshots of all managed instances.
func (m *Manager) List() []InstanceStatus {
	m.mu.RLock()
	defer m.mu.RUnlock()
	out := make([]InstanceStatus, 0, len(m.instances))
	for _, inst := range m.instances {
		out = append(out, inst.Status())
	}
	return out
}

// StopAll concurrently terminates all active managed instances within a bounded deadline.
func (m *Manager) StopAll(fast bool) {
	m.mu.RLock()
	all := make([]*Instance, 0, len(m.instances))
	for _, inst := range m.instances {
		all = append(all, inst)
	}
	m.mu.RUnlock()

	var wg sync.WaitGroup
	for _, inst := range all {
		wg.Add(1)
		go func(i *Instance) {
			defer wg.Done()
			i.Stop(fast)
		}(inst)
	}
	wg.Wait()
}

// PickFreePort finds an available TCP loopback port.
func PickFreePort() (int, error) {
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		return 0, err
	}
	defer ln.Close()
	return ln.Addr().(*net.TCPAddr).Port, nil
}

func shortBundleTag(b string) string {
	parts := strings.Split(b, ".")
	if len(parts) > 0 && parts[len(parts)-1] != "" {
		return parts[len(parts)-1]
	}
	return "app"
}
