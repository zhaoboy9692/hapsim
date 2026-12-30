package engine

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	goruntime "runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"hapsim/internal/control"
	"hapsim/internal/hap"
	"hapsim/internal/manager"
	hr "hapsim/internal/runtime"
)

// NativeSessionConfig configures a zero-Python, zero-copy Go + Rust + Previewer session.
type NativeSessionConfig struct {
	Target              string
	DeviceSpec          string
	Headless            bool
	WindowMode          string
	FloatOnTop          bool
	Appearance          string
	ControlPort         int // -1 disabled, 0 auto, >0 explicit
	ControlBind         string
	ControlUnix         string
	Ability             string
	Slot                string
	Fresh               bool
	Unpack              bool
	FirstShot           string
	ExitAfterFirstFrame bool
	ShmOut              string
	Quiet               bool
	RawLogs             bool
	Owner               string
}

var nativeSessionSeq atomic.Uint64

// NativeSession drives Previewer_adhoc + Rust hapsim-worker with zero Python in the data path.
type NativeSession struct {
	Root   string
	Cfg    NativeSessionConfig
	Bundle *hap.AppBundle
	Device DeviceProfile
	Sandbox *hr.AppSandbox

	appearance    string
	activeAbility string
	entryDir      string
	bridgeDylib   string
	windowDylib   string
	patchedArk    string
	routerMaps    []string
	appStartups   []string

	shmPath       string
	workerCtlSock string
	webviewSock   string
	pipeSockName  string

	workerCmd    *exec.Cmd
	workerDone   chan struct{}
	previewCmd   *exec.Cmd
	previewDone  chan struct{}
	logBus       *manager.AsyncLogBus
	ctlServer    *control.Server

	stopOnce sync.Once
	stopCh   chan struct{}
	quitCh   chan struct{}
	quitOnce sync.Once

	mu           sync.Mutex
	lastNodes    []UiNode
	lastInspLen  int
	recordingOut string
	startedAt    time.Time
	exitedCode   atomic.Int32
}

// WorkerSupportsPreviewerBridge reports whether the compiled Rust hapsim-worker binary
// supports Milestone 2 direct Previewer commandPipe / WS / bidirectional WebView bridging.
func WorkerSupportsPreviewerBridge(workerBin string) bool {
	if workerBin == "" {
		return false
	}
	return exec.Command(workerBin, "--previewer-sock-name", "probe", "--help").Run() == nil
}

// RunNativeSession runs a complete zero-Python Go+Rust+Previewer session until exit or signal.
func RunNativeSession(root string, cfg NativeSessionConfig, sigCh <-chan os.Signal) (int, error) {
	sess, err := StartNativeSession(root, cfg)
	if err != nil {
		return 1, err
	}
	defer sess.Stop(true)

	if cfg.ExitAfterFirstFrame {
		return 0, nil
	}

	select {
	case <-sess.quitCh:
		return 0, nil
	case <-sess.workerDone:
		return 0, nil
	case <-sess.previewDone:
		return int(sess.exitedCode.Load()), nil
	case sig := <-sigCh:
		if !cfg.Quiet {
			fmt.Fprintf(os.Stderr, "[hapsim] received %s; reaping Previewer + Rust worker...\n", sig)
		}
		return 0, nil
	}
}

// StartNativeSession prepares workspace, starts Rust hapsim-worker + Previewer_adhoc + CDP + ControlServer.
func StartNativeSession(root string, cfg NativeSessionConfig) (*NativeSession, error) {
	if goruntime.GOOS != "darwin" {
		return nil, errors.New("native Go+Rust Previewer engine requires macOS ARM64")
	}
	if root == "" {
		root = hr.RepoRoot()
	}
	rtBinDir := hr.FindEngineBinDir(root)
	if rtBinDir == "" {
		return nil, fmt.Errorf("standalone OpenHarmony ArkUI runtime not found for %s; run './hapsim runtime status'", hr.PlatformTag())
	}
	rustWorker := hr.FindRustWorker(root)
	if rustWorker == "" {
		return nil, errors.New("rust/target/release/hapsim-worker not built; run 'cargo build --release' in rust/")
	}

	t0 := time.Now()
	dev, err := ResolveDeviceProfile(cfg.DeviceSpec)
	if err != nil {
		return nil, err
	}
	bundle, err := hap.ParseBundle(cfg.Target, hap.ParseOptions{VerifyChecksum: false})
	if err != nil {
		return nil, err
	}
	if !bundle.AllPlaintext {
		return nil, fmt.Errorf("bundle %s contains encrypted modules (%v)", bundle.BundleName, bundle.EncryptionSummary)
	}

	stateDir := hr.StateDir(root)
	sb, err := hr.OpenSandbox(bundle.BundleName, stateDir, cfg.Slot, cfg.Fresh, os.Getpid())
	if err != nil {
		return nil, err
	}

	app := cfg.Appearance
	if app != "dark" && app != "light" {
		app = "light"
	}
	owner := cfg.Owner
	if owner == "" {
		owner = os.Getenv("HAPSIM_OWNER")
		if owner == "" {
			owner = "Local"
		}
	}

	sess := &NativeSession{
		Root:       root,
		Cfg:        cfg,
		Bundle:     bundle,
		Device:     dev,
		Sandbox:    sb,
		appearance: app,
		stopCh:     make(chan struct{}),
		quitCh:     make(chan struct{}),
		workerDone: make(chan struct{}),
		previewDone: make(chan struct{}),
		startedAt:  time.Now(),
	}

	cleanupOnErr := func() {
		sess.Stop(true)
	}

	// 1. Prepare workspace: unpack/stage, loader.json, pkgContextInfo.json, mock-config.json, dual bundle symlinks
	entryDir, loaderJSON, abName, abPath, initPage, libDirs, err := sess.prepareWorkspace()
	if err != nil {
		cleanupOnErr()
		return nil, err
	}
	sess.entryDir = entryDir
	sess.activeAbility = abName

	// 2. Patch prebuilt hapsim_polyfill.abc in ~1ms (zero compiler/SDK), injecting per-slot device identity
	var hspDir, polyABC string
	if os.Getenv("HAPSIM_NO_POLYFILL") != "1" {
		overlayDir := filepath.Join(sb.TmpDir, "standalone_polyfill")
		dir, _, perr := hr.PrepareStandalonePolyfillDirWithDevice(
			root, overlayDir, entryDir, dev.OrigWidth, dev.OrigHeight, dev.DensityDPI, sb.DeviceConfigMap(),
		)
		if perr == nil {
			hspDir = dir
			polyABC = filepath.Join(dir, "hapsim_polyfill.abc")
		} else {
			cand := filepath.Join(root, "polyfills", "build", "hapsim_polyfill.abc")
			if fileExists(cand) {
				polyABC = cand
			}
		}
	}

	// 3. Ensure ad-hoc signed Previewer matching current runtime bundle
	previewerBin, err := ensureAdhocPreviewer(rtBinDir, stateDir)
	if err != nil {
		cleanupOnErr()
		return nil, err
	}
	sess.bridgeDylib = findBridgeDylib(root)

	// Short unique /tmp paths (macOS sockaddr_un.sun_path <= 104B, collision-free across concurrent containers)
	tag := fmt.Sprintf("%d_%d", os.Getpid(), nativeSessionSeq.Add(1))
	sess.shmPath = fmt.Sprintf("/tmp/hs_%s.hshm", tag)
	sess.workerCtlSock = fmt.Sprintf("/tmp/hs_%s_w.sock", tag)
	sess.pipeSockName = fmt.Sprintf("hs_%s", tag)
	if !cfg.Headless || os.Getenv("HAPSIM_FORCE_HOST_WEBVIEW") == "1" {
		sess.webviewSock = fmt.Sprintf("/tmp/hs_%s_wv.sock", tag)
	}

	wsPort, err := manager.PickFreePort()
	if err != nil {
		cleanupOnErr()
		return nil, err
	}
	dbgPort, err := manager.PickFreePort()
	if err != nil {
		cleanupOnErr()
		return nil, err
	}

	sess.logBus = manager.NewAsyncLogBus("previewer", cfg.Quiet, cfg.RawLogs, os.Stderr, 2048)

	// 4. Launch Rust hapsim-worker (creates SHM ring, binds --previewer-sock-name, --webview-sock, --control-sock, opens Cocoa window)
	title := fmt.Sprintf("%s — hapsim (%s)", bundle.AppLabel, dev.Name)
	wArgs := []string{
		"--shm", sess.shmPath,
		"--control-sock", sess.workerCtlSock,
		"--previewer-sock-name", sess.pipeSockName,
		"--previewer-ws-port", strconv.Itoa(wsPort),
		"--width", strconv.Itoa(dev.Width),
		"--height", strconv.Itoa(dev.Height),
		"--orig-width", strconv.Itoa(dev.OrigWidth),
		"--orig-height", strconv.Itoa(dev.OrigHeight),
		"--scale", fmt.Sprintf("%.3f", dev.Scale),
		"--window-mode", strconv.Itoa(WindowModeToInt(cfg.WindowMode)),
		"--title", title,
		"--subtitle", owner,
	}
	if cfg.Headless {
		wArgs = append(wArgs, "--headless")
	}
	if cfg.FloatOnTop {
		wArgs = append(wArgs, "--float-on-top")
	}
	if sess.webviewSock != "" {
		wArgs = append(wArgs, "--webview-sock", sess.webviewSock)
	}
	if cfg.ShmOut != "" {
		wArgs = append(wArgs, "--shm-out", cfg.ShmOut)
	}
	winDylib := filepath.Join(root, "native", "window", "libhapsim_window.dylib")
	if fileExists(winDylib) {
		if realWin, rerr := filepath.EvalSymlinks(winDylib); rerr == nil {
			winDylib = realWin
		}
		sess.windowDylib = winDylib
		wArgs = append(wArgs, "--window-dylib", winDylib)
	}

	wCmd := exec.Command(rustWorker, wArgs...)
	wCmd.Dir = root
	wCmd.Env = append(os.Environ(), fmt.Sprintf("HAPSIM_PARENT_PID=%d", os.Getpid()))
	wCmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	wOutR, wOutW, err := os.Pipe()
	if err != nil {
		cleanupOnErr()
		return nil, err
	}
	wCmd.Stdout = wOutW
	wCmd.Stderr = wOutW
	if err := wCmd.Start(); err != nil {
		_ = wOutR.Close()
		_ = wOutW.Close()
		cleanupOnErr()
		return nil, fmt.Errorf("start hapsim-worker: %w", err)
	}
	_ = wOutW.Close()
	sess.workerCmd = wCmd
	go func() {
		defer wOutR.Close()
		sess.logBus.DrainReader(wOutR)
	}()
	go func() {
		_ = wCmd.Wait()
		close(sess.workerDone)
	}()

	// Wait up to 4s for Rust worker control socket & Previewer commandPipe to be bound
	pipePath := fmt.Sprintf("/tmp/%s_commandPipe", sess.pipeSockName)
	waitReadyDeadline := time.Now().Add(4 * time.Second)
	for time.Now().Before(waitReadyDeadline) {
		select {
		case <-sess.workerDone:
			cleanupOnErr()
			return nil, fmt.Errorf("hapsim-worker exited early: %s", strings.Join(sess.logBus.Tail(10), " | "))
		default:
		}
		wvReady := sess.webviewSock == "" || fileExistsOrSock(sess.webviewSock)
		if fileExistsOrSock(sess.workerCtlSock) && fileExistsOrSock(pipePath) && fileExists(sess.shmPath) && wvReady {
			break
		}
		time.Sleep(15 * time.Millisecond)
	}
	if !fileExistsOrSock(sess.workerCtlSock) {
		cleanupOnErr()
		return nil, fmt.Errorf("hapsim-worker control socket not ready (%s): %s", sess.workerCtlSock, strings.Join(sess.logBus.Tail(10), " | "))
	}

	// 5. Launch Previewer_adhoc with HAPSIM_SHM_PATH + HAPSIM_SHM_SKIP_JPEG=1 + HAPSIM_WEBVIEW_SOCK
	entryMod := bundle.GetEntry()
	pagesName := "main_pages"
	if entryMod != nil && strings.HasPrefix(entryMod.PagesRef, "$profile:") {
		pagesName = strings.TrimPrefix(entryMod.PagesRef, "$profile:")
	}
	devType := dev.DeviceType
	if devType != "phone" && devType != "tablet" && devType != "wearable" && devType != "tv" && devType != "car" && devType != "2in1" {
		devType = "phone"
	}
	rawN := bundle.BundleName
	if entryMod != nil && entryMod.ModuleName != "" {
		rawN = entryMod.ModuleName
	}
	safeAppName := sanitizeASCIIAppName(rawN)
	previewCfgFile := filepath.Join(sb.SlotDir, ".idea", "previewer", "config.json")

	pArgs := []string{
		"-j", filepath.Join(entryDir, "ets"),
		"-arp", entryDir,
		"-f", previewCfgFile,
		"-s", sess.pipeSockName,
		"-or", strconv.Itoa(dev.OrigWidth), strconv.Itoa(dev.OrigHeight),
		"-cr", strconv.Itoa(dev.Width), strconv.Itoa(dev.Height),
		"-n", safeAppName,
		"-device", devType,
		"-shape", "rect",
		"-sd", strconv.Itoa(dev.DensityDPI),
		"-av", "ACE_2_0",
		"-pm", "Stage",
		"-url", initPage,
		"-pages", pagesName,
		"-cm", sess.appearance,
		"-o", dev.Orientation,
		"-l", "zh_CN",
		"-sm", "dynamic",
		"-refresh", "full",
		"-lws", strconv.Itoa(wsPort),
		"-ljPath", loaderJSON,
		"-d",
		"-p", strconv.Itoa(dbgPort),
		"-abp", abPath,
		"-abn", abName,
	}
	if hspDir != "" {
		pArgs = append(pArgs, "-hsp", hspDir)
	}

	pEnv := sess.buildPreviewerEnv(rtBinDir, libDirs, polyABC)
	pCmd := exec.Command(previewerBin, pArgs...)
	pCmd.Dir = rtBinDir
	pCmd.Env = pEnv
	pCmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	pOutR, pOutW, err := os.Pipe()
	if err != nil {
		cleanupOnErr()
		return nil, err
	}
	pCmd.Stdout = pOutW
	pCmd.Stderr = pOutW
	if err := pCmd.Start(); err != nil {
		_ = pOutR.Close()
		_ = pOutW.Close()
		cleanupOnErr()
		return nil, fmt.Errorf("start Previewer: %w", err)
	}
	_ = pOutW.Close()
	sess.previewCmd = pCmd

	go func() {
		defer pOutR.Close()
		sess.logBus.DrainReader(pOutR)
	}()
	go func() {
		err := pCmd.Wait()
		if err != nil {
			if ee, ok := err.(*exec.ExitError); ok {
				sess.exitedCode.Store(int32(ee.ExitCode()))
			} else {
				sess.exitedCode.Store(1)
			}
		}
		close(sess.previewDone)
	}()

	// 6. Start CDP auto-resume in Go (4x-24x faster cold start + late Sendable resume)
	go RunCDPAutoResume(dbgPort, sess.stopCh, func(msg string) {
		sess.logBus.Emit(msg)
	})

	// 7. Wait for first zero-copy frame presented by Rust worker (default 35s for commercial apps)
	ffTimeoutSec := 35.0
	if envT := os.Getenv("HAPSIM_FIRST_FRAME_TIMEOUT"); envT != "" {
		if v, err := strconv.ParseFloat(envT, 64); err == nil && v > 0 {
			ffTimeoutSec = v
		}
	}
	ffDeadline := time.Now().Add(time.Duration(ffTimeoutSec * float64(time.Second)))
	for time.Now().Before(ffDeadline) {
		select {
		case <-sess.previewDone:
			tail := strings.Join(sess.logBus.Tail(12), " | ")
			cleanupOnErr()
			return nil, fmt.Errorf("Previewer exited early (rc=%d): %s", sess.exitedCode.Load(), tail)
		case <-sess.workerDone:
			cleanupOnErr()
			return nil, errors.New("hapsim-worker exited before first frame")
		default:
		}
		if rep, err := sess.workerRPC(map[string]any{"op": "stats"}); err == nil {
			if f, _ := rep["frames"].(float64); f >= 1 {
				break
			}
		}
		time.Sleep(60 * time.Millisecond)
	}

	firstMs := time.Since(t0).Milliseconds()
	if cfg.FirstShot != "" {
		absShot, _ := filepath.Abs(cfg.FirstShot)
		_, _ = sess.workerRPC(map[string]any{"op": "shot", "path": absShot})
	}

	// 8. Start compatible TCP/Unix control server if requested
	if cfg.ControlPort >= 0 || cfg.ControlUnix != "" {
		srv := control.NewServer(sess.handleControlCmd, cfg.ControlPort, cfg.ControlBind, cfg.ControlUnix)
		port, upath, err := srv.Start()
		if err != nil {
			cleanupOnErr()
			return nil, err
		}
		sess.ctlServer = srv
		_ = sb.PublishInstance(port, upath, map[string]string{
			"bundle":   bundle.BundleName,
			"label":    bundle.AppLabel,
			"hap":      bundle.InputPath,
			"device":   dev.Name,
			"owner":    owner,
			"engine":   "arkui-shm-rust",
			"display":  "cocoa-iosurface-rust",
			"headless": bool01(cfg.Headless),
			"slot":     sb.Slot,
		})
		if !cfg.Quiet {
			desc := ""
			if port > 0 {
				desc = fmt.Sprintf("127.0.0.1:%d", port)
			}
			if upath != "" {
				if desc != "" {
					desc += " "
				}
				desc += "unix:" + upath
			}
			fmt.Fprintf(os.Stderr, "[hapsim] control listening on %s\n", desc)
		}
	}

	if !cfg.Quiet {
		fmt.Fprintf(os.Stderr, "[hapsim] zero-copy Go+Rust first frame in %d ms | %s (%dx%d, shm=%s, headless=%v)\n",
			firstMs, bundle.BundleName, dev.Width, dev.Height, sess.shmPath, cfg.Headless)
	}
	return sess, nil
}

func (s *NativeSession) prepareWorkspace() (string, string, string, string, string, []string, error) {
	entryMod := s.Bundle.GetEntry()
	if entryMod == nil {
		return "", "", "", "", "", nil, errors.New("bundle has no entry module")
	}

	modDirs := make(map[string]string, len(s.Bundle.LoadOrder))
	var workRoot, entryDir string

	if len(s.Bundle.Modules) == 1 && entryMod.SourceKind == "unpacked_dir" {
		srcEntry, _ := filepath.Abs(entryMod.SourcePath)
		workRoot = filepath.Join(s.Sandbox.TmpDir, "stage")
		entryDir = filepath.Join(workRoot, entryMod.ModuleName)
		if err := os.MkdirAll(entryDir, 0o755); err != nil {
			return "", "", "", "", "", nil, err
		}
		entries, err := os.ReadDir(srcEntry)
		if err != nil {
			return "", "", "", "", "", nil, err
		}
		for _, item := range entries {
			src := filepath.Join(srcEntry, item.Name())
			dst := filepath.Join(entryDir, item.Name())
			if _, lerr := os.Lstat(dst); lerr == nil {
				continue
			}
			if item.Name() == "module.json" {
				raw, _ := os.ReadFile(src)
				_ = os.WriteFile(dst, raw, 0o644)
			} else {
				_ = os.Symlink(src, dst)
			}
		}
		modDirs[entryMod.ModuleName] = entryDir
	} else {
		workRoot = filepath.Join(s.Sandbox.StateDir, "unpacked", s.Bundle.BundleName)
		if _, err := hap.ExtractBundle(s.Bundle, workRoot, false); err != nil {
			return "", "", "", "", "", nil, err
		}
		for _, mname := range s.Bundle.LoadOrder {
			modDirs[mname] = filepath.Join(workRoot, mname)
		}
		entryDir = modDirs[entryMod.ModuleName]
	}

	loaderJSON, err := hap.MergeWorkspaceMetadata(s.Bundle, workRoot, modDirs)
	if err != nil {
		return "", "", "", "", "", nil, err
	}
	_, _ = hr.MergeMockConfig(s.Root, entryDir)
	_ = s.Sandbox.SetupBundleSymlinks(s.Bundle)
	s.Sandbox.SanitizeSlotOnLaunch(s.Bundle)

	abName := s.Cfg.Ability
	if abName == "" {
		abName = entryMod.MainElement
	}
	if abName == "" {
		abName = "EntryAbility"
	}
	abSrc := ""
	for _, ab := range entryMod.Abilities {
		if ab.Name == abName {
			abSrc = ab.SrcEntry
			break
		}
	}
	if abSrc == "" && len(entryMod.Abilities) > 0 {
		abName = entryMod.Abilities[0].Name
		abSrc = entryMod.Abilities[0].SrcEntry
	}
	if abSrc == "" {
		abSrc = fmt.Sprintf("ets/entryability/%s.ets", abName)
	}
	abPath := strings.TrimPrefix(strings.TrimPrefix(abSrc, "./"), "/")
	abPath = regexp.MustCompile(`(?i)\.(ets|ts|js)$`).ReplaceAllString(abPath, ".abc")
	if !strings.HasSuffix(abPath, ".abc") {
		abPath += ".abc"
	}

	initPage := "pages/Index"
	if len(entryMod.Pages) > 0 {
		initPage = entryMod.Pages[0]
	}

	var libDirs []string
	seenLib := map[string]struct{}{}
	addLibDir := func(p string) {
		if st, err := os.Stat(p); err == nil && st.IsDir() {
			if _, ok := seenLib[p]; !ok {
				seenLib[p] = struct{}{}
				libDirs = append(libDirs, p)
			}
		}
	}
	var routerMaps, appStartups []string
	seenRM := map[string]struct{}{}
	seenAS := map[string]struct{}{}

	for _, mname := range s.Bundle.LoadOrder {
		mdir := modDirs[mname]
		mod := s.Bundle.Modules[mname]
		for _, rel := range mod.NativeLibDirs {
			addLibDir(filepath.Join(mdir, rel))
		}
		for _, defSub := range []string{"libs/arm64-v8a", "libs/arm64-v8a/ohos", "libs/arm64-v8a/runtime"} {
			addLibDir(filepath.Join(mdir, defSub))
		}
		if mod.RouterMapRef != "" {
			pn := strings.TrimPrefix(mod.RouterMapRef, "$profile:")
			pf := filepath.Join(mdir, "resources", "base", "profile", pn+".json")
			if fileExists(pf) {
				if _, ok := seenRM[pf]; !ok {
					seenRM[pf] = struct{}{}
					routerMaps = append(routerMaps, pf)
				}
			}
		}
		if mod.AppStartupRef != "" {
			pn := strings.TrimPrefix(mod.AppStartupRef, "$profile:")
			pf := filepath.Join(mdir, "resources", "base", "profile", pn+".json")
			if fileExists(pf) {
				if _, ok := seenAS[pf]; !ok {
					seenAS[pf] = struct{}{}
					appStartups = append(appStartups, pf)
				}
			}
		}
	}
	s.routerMaps = routerMaps
	s.appStartups = appStartups

	if !fileExists(filepath.Join(entryDir, "ets", "modules.abc")) {
		return "", "", "", "", "", nil, fmt.Errorf("entry module lacks ets/modules.abc in %s", entryDir)
	}
	return entryDir, loaderJSON, abName, abPath, initPage, libDirs, nil
}

func (s *NativeSession) buildPreviewerEnv(rtBinDir string, libDirs []string, polyABC string) []string {
	envMap := make(map[string]string)
	for _, kv := range os.Environ() {
		if k, v, ok := strings.Cut(kv, "="); ok {
			envMap[k] = v
		}
	}

	arkDir := filepath.Join(s.Root, "native", "bridge", "build")
	if s.bridgeDylib != "" {
		realBridge, err := filepath.EvalSymlinks(s.bridgeDylib)
		if err != nil {
			realBridge = s.bridgeDylib
		}
		if prev := envMap["DYLD_INSERT_LIBRARIES"]; prev != "" {
			envMap["DYLD_INSERT_LIBRARIES"] = realBridge + ":" + prev
		} else {
			envMap["DYLD_INSERT_LIBRARIES"] = realBridge
		}
		arkDir = filepath.Dir(realBridge)
	}

	var dyldParts []string
	patchedArk := filepath.Join(arkDir, "libark_jsruntime.dylib")
	rtArk := filepath.Join(rtBinDir, "libark_jsruntime.dylib")
	if os.Getenv("HAPSIM_NO_PATCHED_ARK") != "1" && fileExists(patchedArk) {
		useLocal := !fileExists(rtArk)
		if !useLocal {
			st1, e1 := os.Stat(patchedArk)
			st2, e2 := os.Stat(rtArk)
			if e1 == nil && e2 == nil {
				diff := st1.Size() - st2.Size()
				if diff < 0 {
					diff = -diff
				}
				useLocal = diff <= 512*1024
			}
		}
		if useLocal {
			dyldParts = append(dyldParts, arkDir)
			s.patchedArk = patchedArk
		}
	}
	for _, d := range hr.FindEngineLibDirs(s.Root) {
		dyldParts = appendUniqueStr(dyldParts, d)
	}
	if len(dyldParts) > 0 {
		joined := strings.Join(dyldParts, ":")
		if prev := envMap["DYLD_LIBRARY_PATH"]; prev != "" {
			envMap["DYLD_LIBRARY_PATH"] = joined + ":" + prev
		} else {
			envMap["DYLD_LIBRARY_PATH"] = joined
		}
	}

	if rtDir := hr.FindRuntimeDir(s.Root); rtDir != "" {
		if envMap["HAPSIM_RUNTIME_DIR"] == "" {
			envMap["HAPSIM_RUNTIME_DIR"] = rtDir
		}
	}
	if len(libDirs) > 0 {
		j := strings.Join(libDirs, ":")
		envMap["HAPSIM_APP_LIB_DIRS"] = j
		envMap["HAPSIM_LIB_DIRS"] = j
		envMap["HAPSIM_NATIVE_LIB_DIR"] = libDirs[0]
	}
	for _, cand := range []string{
		filepath.Join(s.Root, "native", "elf", "build", "libhapsim_elf.dylib"),
		filepath.Join(s.Root, "native", "elf", "libhapsim_elf.dylib"),
	} {
		if fileExists(cand) {
			envMap["HAPSIM_ELF_LIB"] = cand
			envMap["HAPSIM_ELF_DYLIB"] = cand
			break
		}
	}

	entryMod := s.Bundle.GetEntry()
	modName := "entry"
	if entryMod != nil && entryMod.ModuleName != "" {
		modName = entryMod.ModuleName
	}
	envMap["HAPSIM_BUNDLE_NAME"] = s.Bundle.BundleName
	envMap["HAPSIM_MODULE_NAME"] = modName
	envMap["HAPSIM_ABILITY_NAME"] = s.activeAbility
	envMap["HAPSIM_SANDBOX_ROOT"] = s.Sandbox.SlotDir
	envMap["HAPSIM_SANDBOX_DIR"] = s.Sandbox.SlotDir
	if s.Sandbox != nil && s.Sandbox.Device != nil {
		envMap["HAPSIM_DEVICE_SERIAL"] = s.Sandbox.Device.Serial
		envMap["HAPSIM_DEVICE_UDID"] = s.Sandbox.Device.UDID
		envMap["HAPSIM_DEVICE_ODID"] = s.Sandbox.Device.ODID
		envMap["HAPSIM_DEVICE_OAID"] = s.Sandbox.Device.OAID
	}
	if envMap["HAPSIM_FIX_RELEASE_INSPECTOR"] == "" {
		envMap["HAPSIM_FIX_RELEASE_INSPECTOR"] = "1"
	}
	if len(s.Bundle.LoadOrder) > 1 {
		envMap["HAPSIM_ALL_MODULES"] = strings.Join(s.Bundle.LoadOrder, ":")
	}
	if len(s.routerMaps) > 0 {
		envMap["HAPSIM_ROUTER_MAP_JSON"] = strings.Join(s.routerMaps, ":")
	}
	if len(s.appStartups) > 0 {
		envMap["HAPSIM_APP_STARTUP_JSON"] = strings.Join(s.appStartups, ":")
	}
	rawfileDir := filepath.Join(s.entryDir, "resources", "rawfile")
	if st, err := os.Stat(rawfileDir); err == nil && st.IsDir() {
		envMap["HAPSIM_RAWFILE_ROOT"] = rawfileDir
	}
	polyDir := filepath.Join(s.Root, "polyfills")
	if st, err := os.Stat(polyDir); err == nil && st.IsDir() {
		envMap["HAPSIM_POLYFILL_DIR"] = polyDir
	}
	if polyABC != "" {
		envMap["HAPSIM_POLYFILL_ABC"] = polyABC
	}
	if s.webviewSock != "" {
		envMap["HAPSIM_WEBVIEW_SOCK"] = s.webviewSock
	}

	// Zero-copy SHM bridge export!
	envMap["HAPSIM_SHM_PATH"] = s.shmPath
	if envMap["HAPSIM_SHM_SKIP_JPEG"] == "" {
		envMap["HAPSIM_SHM_SKIP_JPEG"] = "1"
	}
	envMap["HAPSIM_PARENT_PID"] = strconv.Itoa(os.Getpid())

	out := make([]string, 0, len(envMap))
	for k, v := range envMap {
		out = append(out, k+"="+v)
	}
	return out
}

// workerRPC sends a single NDJSON request to Rust hapsim-worker --control-sock and parses the reply.
func (s *NativeSession) workerRPC(req map[string]any) (map[string]any, error) {
	return s.workerRPCTimeout(req, 6*time.Second)
}

func (s *NativeSession) workerRPCTimeout(req map[string]any, timeout time.Duration) (map[string]any, error) {
	conn, err := net.DialTimeout("unix", s.workerCtlSock, min(timeout, 1500*time.Millisecond))
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(timeout))
	raw, err := json.Marshal(req)
	if err != nil {
		return nil, err
	}
	if _, err := conn.Write(append(raw, '\n')); err != nil {
		return nil, err
	}
	br := bufio.NewReader(conn)
	line, err := br.ReadBytes('\n')
	if err != nil {
		return nil, err
	}
	var rep map[string]any
	if err := json.Unmarshal(line, &rep); err != nil {
		return nil, err
	}
	return rep, nil
}

func (s *NativeSession) fetchInspectorNodes() []UiNode {
	rep, err := s.workerRPC(map[string]any{"op": "inspector"})
	if err != nil || rep == nil {
		s.mu.Lock()
		defer s.mu.Unlock()
		return s.lastNodes
	}
	res, ok := rep["result"]
	if !ok || res == nil {
		s.mu.Lock()
		defer s.mu.Unlock()
		return s.lastNodes
	}
	rawStr := ""
	if rs, ok := res.(string); ok {
		rawStr = rs
	} else if b, err := json.Marshal(res); err == nil {
		rawStr = string(b)
	}
	nodes := ParseInspectorTree(res, s.Device.OrigWidth, s.Device.OrigHeight)
	if len(nodes) > 0 && (s.Device.OrigWidth != s.Device.Width || s.Device.OrigHeight != s.Device.Height) {
		sx := float64(s.Device.Width) / float64(max(1, s.Device.OrigWidth))
		sy := float64(s.Device.Height) / float64(max(1, s.Device.OrigHeight))
		var scaleTree func(n *UiNode)
		scaleTree = func(n *UiNode) {
			n.Bounds[0] = int(float64(n.Bounds[0])*sx + 0.5)
			n.Bounds[1] = int(float64(n.Bounds[1])*sy + 0.5)
			n.Bounds[2] = int(float64(n.Bounds[2])*sx + 0.5)
			n.Bounds[3] = int(float64(n.Bounds[3])*sy + 0.5)
			for i := range n.Children {
				scaleTree(&n.Children[i])
			}
		}
		for i := range nodes {
			scaleTree(&nodes[i])
		}
	}
	s.mu.Lock()
	s.lastInspLen = len(rawStr)
	if len(nodes) > 0 {
		s.lastNodes = nodes
	}
	out := s.lastNodes
	s.mu.Unlock()
	return out
}

func (s *NativeSession) currentFrameCount() int64 {
	rep, err := s.workerRPC(map[string]any{"op": "stats"})
	if err != nil {
		return 0
	}
	if f, ok := rep["frames"].(float64); ok {
		return int64(f)
	}
	return 0
}

func (s *NativeSession) waitNextFrame(prev int64, timeout time.Duration) {
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if s.currentFrameCount() > prev {
			return
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func (s *NativeSession) tryWebViewTap(x, y float64) bool {
	if s.Cfg.Headless || s.webviewSock == "" {
		return false
	}
	rep, err := s.workerRPCTimeout(map[string]any{
		"op":     "navigate",
		"webId":  1,
		"action": fmt.Sprintf("tap:%.1f,%.1f", x, y),
	}, 1500*time.Millisecond)
	if err != nil || rep == nil {
		return false
	}
	ok, _ := rep["ok"].(bool)
	return ok
}

func (s *NativeSession) tryWebViewSwipe(x1, y1, x2, y2 float64) bool {
	if s.Cfg.Headless || s.webviewSock == "" {
		return false
	}
	rep, err := s.workerRPCTimeout(map[string]any{
		"op":     "navigate",
		"webId":  1,
		"action": fmt.Sprintf("swipe:%.1f,%.1f,%.1f,%.1f", x1, y1, x2, y2),
	}, 1500*time.Millisecond)
	if err != nil || rep == nil {
		return false
	}
	ok, _ := rep["ok"].(bool)
	return ok
}

func (s *NativeSession) handleControlCmd(verb, arg string) string {
	switch verb {
	case "ping":
		return "pong"
	case "info":
		wStats, _ := s.workerRPC(map[string]any{"op": "stats"})
		frames := int64(0)
		if f, ok := wStats["frames"].(float64); ok {
			frames = int64(f)
		}
		s.mu.Lock()
		inspLen := s.lastInspLen
		s.mu.Unlock()
		devSerial, devODID := "", ""
		if s.Sandbox != nil && s.Sandbox.Device != nil {
			devSerial = s.Sandbox.Device.Serial
			devODID = s.Sandbox.Device.ODID
		}
		payload := map[string]any{
			"bundleName":        s.Bundle.BundleName,
			"appLabel":          s.Bundle.AppLabel,
			"versionName":       s.Bundle.VersionName,
			"versionCode":       s.Bundle.VersionCode,
			"entryModule":       s.Bundle.EntryModule,
			"mainAbility":       s.Bundle.MainAbility,
			"activeAbility":     s.activeAbility,
			"engine":            "arkui-shm-rust",
			"displayBackend":    "cocoa-iosurface-rust",
			"headless":          s.Cfg.Headless,
			"device":            s.Device.Name,
			"deviceSerial":      devSerial,
			"deviceODID":        devODID,
			"width":             s.Device.Width,
			"height":            s.Device.Height,
			"scale":             s.Device.Scale,
			"orientation":       s.Device.Orientation,
			"appearance":        s.appearance,
			"pid":               os.Getpid(),
			"slot":              s.Sandbox.Slot,
			"frames":            frames,
			"allPlaintext":      s.Bundle.AllPlaintext,
			"encryption":        s.Bundle.EncryptionSummary,
			"modulesCount":      len(s.Bundle.Modules),
			"soCount":           s.Bundle.TotalSoCount,
			"bridgeDylib":       s.bridgeDylib,
			"windowDylib":       s.windowDylib,
			"patchedArkRuntime": s.patchedArk,
			"shmPath":           s.shmPath,
			"inspectorRawLen":   inspLen,
		}
		b, _ := json.Marshal(payload)
		return string(b)

	case "stats":
		rep, err := s.workerRPC(map[string]any{"op": "stats"})
		if err != nil {
			return "error: " + err.Error()
		}
		rep["pid"] = os.Getpid()
		rep["slot"] = s.Sandbox.Slot
		rep["shmPath"] = s.shmPath
		b, _ := json.Marshal(rep)
		return string(b)

	case "shot":
		outPath := strings.TrimSpace(arg)
		if outPath == "" {
			outPath = filepath.Join(s.Sandbox.ScreenshotsDir, fmt.Sprintf("shot-%d.png", time.Now().UnixMilli()))
		}
		absOut, _ := filepath.Abs(outPath)
		rep, err := s.workerRPC(map[string]any{"op": "shot", "path": absOut})
		if err != nil {
			return "error: " + err.Error()
		}
		if ok, _ := rep["ok"].(bool); !ok {
			return fmt.Sprintf("error: %v", rep["error"])
		}
		return fmt.Sprintf("ok %s %dx%d", absOut, s.Device.Width, s.Device.Height)

	case "nodes":
		return FormatNodesLine(s.fetchInspectorNodes())

	case "tree", "viewtree":
		nodes := s.fetchInspectorNodes()
		if strings.EqualFold(strings.TrimSpace(arg), "json") || strings.TrimSpace(arg) == "--json" {
			b, _ := json.Marshal(nodes)
			return string(b)
		}
		return FormatTreeIndented(nodes)

	case "tap":
		parts := strings.Fields(arg)
		if len(parts) < 2 {
			return "error: usage: tap X Y"
		}
		x, _ := strconv.ParseFloat(parts[0], 64)
		y, _ := strconv.ParseFloat(parts[1], 64)
		if s.tryWebViewTap(x, y) {
			time.Sleep(120 * time.Millisecond)
			return fmt.Sprintf("ok %d,%d", int(x+0.5), int(y+0.5))
		}
		before := s.currentFrameCount()
		if _, err := s.workerRPC(map[string]any{"op": "tap", "x": x, "y": y}); err != nil {
			return "error: " + err.Error()
		}
		s.waitNextFrame(before, 350*time.Millisecond)
		return fmt.Sprintf("ok %d,%d", int(x+0.5), int(y+0.5))

	case "tap-text":
		needle := strings.ToLower(strings.Trim(strings.TrimSpace(arg), `"'`))
		if needle == "" {
			return "error: usage: tap-text TEXT"
		}
		nodes := FlattenNodes(s.fetchInspectorNodes())
		var found *UiNode
		for i := range nodes {
			n := &nodes[i]
			cand := strings.ToLower(firstNonEmpty(n.Text, n.Desc, n.Hint))
			if cand == needle {
				found = n
				break
			}
		}
		if found == nil {
			for i := range nodes {
				n := &nodes[i]
				cand := strings.ToLower(firstNonEmpty(n.Text, n.Desc, n.Hint))
				if strings.Contains(cand, needle) {
					found = n
					break
				}
			}
		}
		if found == nil {
			return "not found: " + strings.TrimSpace(arg)
		}
		cx, cy := found.Center()
		before := s.currentFrameCount()
		_, _ = s.workerRPC(map[string]any{"op": "tap", "x": float64(cx), "y": float64(cy)})
		s.waitNextFrame(before, 350*time.Millisecond)
		return fmt.Sprintf("tapped %d,%d", cx, cy)

	case "swipe", "drag":
		parts := strings.Fields(arg)
		if len(parts) < 4 {
			return fmt.Sprintf("error: usage: %s X1 Y1 X2 Y2 [MS]", verb)
		}
		x1, _ := strconv.ParseFloat(parts[0], 64)
		y1, _ := strconv.ParseFloat(parts[1], 64)
		x2, _ := strconv.ParseFloat(parts[2], 64)
		y2, _ := strconv.ParseFloat(parts[3], 64)
		ms := 240
		if len(parts) >= 5 {
			if v, err := strconv.Atoi(parts[4]); err == nil && v >= 60 && v <= 3000 {
				ms = v
			}
		}
		if s.tryWebViewSwipe(x1, y1, x2, y2) {
			time.Sleep(120 * time.Millisecond)
			return "ok"
		}
		before := s.currentFrameCount()
		if _, err := s.workerRPC(map[string]any{"op": "swipe", "x1": x1, "y1": y1, "x2": x2, "y2": y2, "durationMs": ms}); err != nil {
			return "error: " + err.Error()
		}
		s.waitNextFrame(before, 450*time.Millisecond)
		return "ok"

	case "wheel":
		parts := strings.Fields(arg)
		if len(parts) < 3 {
			return "error: usage: wheel X Y DELTA"
		}
		x, _ := strconv.ParseFloat(parts[0], 64)
		y, _ := strconv.ParseFloat(parts[1], 64)
		dy, _ := strconv.ParseFloat(parts[2], 64)
		if _, err := s.workerRPC(map[string]any{"op": "wheel", "x": x, "y": y, "delta": dy}); err != nil {
			return "error: " + err.Error()
		}
		return "ok"

	case "text", "type":
		if arg == "" {
			return fmt.Sprintf("error: usage: %s TEXT", verb)
		}
		if _, err := s.workerRPC(map[string]any{"op": "text", "text": arg}); err != nil {
			return "error: " + err.Error()
		}
		return fmt.Sprintf("ok %d chars", len([]rune(arg)))

	case "key":
		parts := strings.Fields(arg)
		if len(parts) == 0 {
			return "error: usage: key NAME [COUNT] [MODS]"
		}
		cnt := 1
		if len(parts) >= 2 {
			if n, err := strconv.Atoi(parts[1]); err == nil && n >= 1 && n <= 100 {
				cnt = n
			}
		}
		mods := 0
		if len(parts) >= 3 {
			if m, err := strconv.ParseInt(parts[2], 0, 32); err == nil {
				mods = int(m)
			}
		}
		kn := strings.ToUpper(parts[0])
		code := 0
		if n, err := strconv.Atoi(kn); err == nil {
			code = n
		} else {
			code = ohosKeyCodes[kn]
		}
		for i := 0; i < cnt; i++ {
			if code > 0 {
				_, _ = s.workerRPC(map[string]any{"op": "key", "keycode": code, "modifiers": mods})
			} else {
				_, _ = s.workerRPC(map[string]any{"op": "key", "name": parts[0], "modifiers": mods})
			}
		}
		return "ok"

	case "back":
		_, _ = s.workerRPC(map[string]any{"op": "back"})
		return "ok"

	case "home":
		_, _ = s.workerRPC(map[string]any{"op": "home"})
		return "ok"

	case "appearance":
		mode := strings.ToLower(strings.TrimSpace(arg))
		if mode == "" || mode == "toggle" {
			if s.appearance == "light" {
				mode = "dark"
			} else {
				mode = "light"
			}
		}
		s.appearance = mode
		_, _ = s.workerRPC(map[string]any{"op": "appearance", "mode": mode})
		return "ok " + mode

	case "logs":
		a := strings.TrimSpace(arg)
		if a == "clear" {
			s.logBus.Clear()
			return "ok"
		}
		limit := 50
		if n, err := strconv.Atoi(a); err == nil && n > 0 {
			limit = n
		}
		lines := s.logBus.Tail(limit)
		if len(lines) == 0 {
			return "(no logs)"
		}
		return strings.Join(lines, " | ")

	case "launch":
		ab := strings.TrimSpace(arg)
		if ab == "" {
			ab = s.Bundle.MainAbility
		}
		if ab == "" {
			ab = "EntryAbility"
		}
		s.activeAbility = ab
		return "ok " + ab

	case "events":
		b, _ := json.Marshal(map[string]any{"next": 0, "events": []any{}})
		return string(b)

	case "rotate":
		d := strings.ToLower(strings.TrimSpace(arg))
		targetO := d
		if d != "portrait" && d != "landscape" {
			if s.Device.Orientation == "portrait" {
				targetO = "landscape"
			} else {
				targetO = "portrait"
			}
		}
		s.Device = s.Device.Rotated(targetO)
		_, _ = s.workerRPC(map[string]any{
			"op":     "resize",
			"width":  s.Device.Width,
			"height": s.Device.Height,
			"scale":  s.Device.Scale,
		})
		_, _ = s.workerRPC(map[string]any{
			"op":      "pipe",
			"command": "Orientation",
			"type":    "set",
			"args":    map[string]any{"Orientation": s.Device.Orientation},
		})
		return fmt.Sprintf("ok %s %dx%d", s.Device.Orientation, s.Device.Width, s.Device.Height)

	case "device", "resize":
		spec := strings.TrimSpace(arg)
		if spec == "" {
			return fmt.Sprintf("%s %dx%d@%.2f", s.Device.Name, s.Device.Width, s.Device.Height, s.Device.Scale)
		}
		nd, err := ResolveDeviceProfile(spec)
		if err != nil {
			return "error: " + err.Error()
		}
		s.Device = nd
		_, _ = s.workerRPC(map[string]any{
			"op":     "resize",
			"width":  nd.Width,
			"height": nd.Height,
			"scale":  nd.Scale,
		})
		return fmt.Sprintf("ok %s %dx%d", nd.Name, nd.Width, nd.Height)

	case "record":
		parts := strings.Fields(arg)
		if len(parts) == 0 {
			s.mu.Lock()
			rp := s.recordingOut
			s.mu.Unlock()
			if rp != "" {
				return "recording " + rp
			}
			return "idle"
		}
		sub := strings.ToLower(parts[0])
		if sub == "start" {
			out := ""
			if len(parts) >= 2 {
				out = parts[1]
			} else {
				out = filepath.Join(s.Sandbox.ScreenshotsDir, fmt.Sprintf("rec-%d.mp4", time.Now().Unix()))
			}
			absOut, _ := filepath.Abs(out)
			rep, err := s.workerRPC(map[string]any{"op": "record", "action": "start", "path": absOut})
			if err != nil || rep["ok"] != true {
				return fmt.Sprintf("error: record start failed: %v %v", err, rep)
			}
			s.mu.Lock()
			s.recordingOut = absOut
			s.mu.Unlock()
			return "ok " + absOut
		}
		if sub == "stop" {
			rep, err := s.workerRPC(map[string]any{"op": "record", "action": "stop"})
			s.mu.Lock()
			s.recordingOut = ""
			s.mu.Unlock()
			if err != nil || rep["ok"] != true {
				return fmt.Sprintf("error: record stop failed: %v %v", err, rep)
			}
			return fmt.Sprintf("ok %vms", rep["durationMs"])
		}
		return "error: usage: record [start FILE|stop]"

	case "settle":
		return "settled 0ms"

	case "window":
		parts := strings.Fields(arg)
		if len(parts) == 0 {
			rep, _ := s.workerRPC(map[string]any{"op": "stats"})
			return fmt.Sprintf("%s %dx%d@%.2f", boolStr(s.Cfg.Headless, "headless", "visible"), s.Device.Width, s.Device.Height, s.Device.Scale) +
				fmt.Sprintf(" frames=%v", rep["frames"])
		}
		sub := strings.ToLower(parts[0])
		switch sub {
		case "front", "show", "nofocus", "background", "minimize", "minimized", "hide", "hidden":
			_, _ = s.workerRPC(map[string]any{"op": "window_mode", "mode": sub})
			return "ok " + sub
		case "float":
			en := len(parts) >= 2 && (parts[1] == "on" || parts[1] == "1" || parts[1] == "true")
			_, _ = s.workerRPC(map[string]any{"op": "window_mode", "mode": s.Cfg.WindowMode, "float": en})
			return fmt.Sprintf("ok float=%s", boolStr(en, "on", "off"))
		case "size":
			rep, _ := s.workerRPC(map[string]any{"op": "window_stats"})
			vw, _ := rep["viewWidth"].(float64)
			vh, _ := rep["viewHeight"].(float64)
			if vw <= 0 || vh <= 0 {
				vw = float64(s.Device.Width) / float64(s.Device.Scale)
				vh = float64(s.Device.Height) / float64(s.Device.Scale)
			}
			return fmt.Sprintf("%.1fx%.1f -> %dx%d", vw, vh, s.Device.Width, s.Device.Height)
		case "view-click":
			if len(parts) >= 3 {
				vx, _ := strconv.ParseFloat(parts[1], 64)
				vy, _ := strconv.ParseFloat(parts[2], 64)
				sx, sy := float64(s.Device.Scale), float64(s.Device.Scale)
				if rep, err := s.workerRPC(map[string]any{"op": "window_stats"}); err == nil {
					if vw, _ := rep["viewWidth"].(float64); vw > 1 {
						sx = float64(s.Device.Width) / vw
					}
					if vh, _ := rep["viewHeight"].(float64); vh > 1 {
						sy = float64(s.Device.Height) / vh
					}
				}
				dx := vx * sx
				dy := vy * sy
				if s.tryWebViewTap(dx, dy) {
					time.Sleep(120 * time.Millisecond)
					return fmt.Sprintf("ok view=(%.1f,%.1f) dev=(%.1f,%.1f)", vx, vy, dx, dy)
				}
				before := s.currentFrameCount()
				_, _ = s.workerRPC(map[string]any{"op": "view_click", "action": 0, "x": vx, "y": vy})
				s.waitNextFrame(before, 450*time.Millisecond)
				return fmt.Sprintf("ok view=(%.1f,%.1f) dev=(%.1f,%.1f)", vx, vy, dx, dy)
			}
		case "view-drag":
			if len(parts) >= 5 {
				vx1, _ := strconv.ParseFloat(parts[1], 64)
				vy1, _ := strconv.ParseFloat(parts[2], 64)
				vx2, _ := strconv.ParseFloat(parts[3], 64)
				vy2, _ := strconv.ParseFloat(parts[4], 64)
				ms := 240
				if len(parts) >= 6 {
					if v, err := strconv.Atoi(parts[5]); err == nil && v >= 60 {
						ms = v
					}
				}
				sx, sy := float64(s.Device.Scale), float64(s.Device.Scale)
				if rep, err := s.workerRPC(map[string]any{"op": "window_stats"}); err == nil {
					if vw, _ := rep["viewWidth"].(float64); vw > 1 {
						sx = float64(s.Device.Width) / vw
					}
					if vh, _ := rep["viewHeight"].(float64); vh > 1 {
						sy = float64(s.Device.Height) / vh
					}
				}
				before := s.currentFrameCount()
				_, _ = s.workerRPC(map[string]any{
					"op": "swipe", "x1": vx1 * sx, "y1": vy1 * sy, "x2": vx2 * sx, "y2": vy2 * sy, "durationMs": ms,
				})
				s.waitNextFrame(before, 450*time.Millisecond)
				return fmt.Sprintf("ok view=(%.1f,%.1f)->(%.1f,%.1f) dev=(%.1f,%.1f)->(%.1f,%.1f)",
					vx1, vy1, vx2, vy2, vx1*sx, vy1*sy, vx2*sx, vy2*sy)
			}
		case "view-key":
			if len(parts) >= 2 {
				kcode, _ := strconv.Atoi(parts[1])
				mods := 0
				if len(parts) >= 3 {
					if m, err := strconv.ParseInt(parts[2], 0, 32); err == nil {
						mods = int(m)
					}
				}
				_, _ = s.workerRPC(map[string]any{"op": "key", "keycode": kcode, "modifiers": mods})
				return fmt.Sprintf("ok key=%d mods=%d", kcode, mods)
			}
		case "view-char":
			if _, rawTxt, ok := strings.Cut(strings.TrimSpace(arg), " "); ok && rawTxt != "" {
				_, _ = s.workerRPC(map[string]any{"op": "text", "text": rawTxt})
				return fmt.Sprintf("ok chars=%d", len([]rune(rawTxt)))
			}
		}
		return "error: unsupported window subcommand: " + arg

	case "webview":
		if strings.TrimSpace(arg) == "" {
			b, _ := json.Marshal(map[string]any{"ok": s.webviewSock != "", "sock": s.webviewSock})
			return string(b)
		}
		var obj map[string]any
		if err := json.Unmarshal([]byte(arg), &obj); err != nil {
			return "error: invalid webview JSON: " + err.Error()
		}
		rep, err := s.workerRPC(obj)
		if err != nil {
			return "error: " + err.Error()
		}
		b, _ := json.Marshal(rep)
		return string(b)

	case "quit":
		s.quitOnce.Do(func() { close(s.quitCh) })
		return "ok"

	default:
		return fmt.Sprintf("error: unknown command '%s'", verb)
	}
}

// Stop terminates ControlServer, Previewer_adhoc, and Rust hapsim-worker within 0.2s (zero orphans).
func (s *NativeSession) Stop(fast bool) {
	if s == nil {
		return
	}
	s.stopOnce.Do(func() {
		close(s.stopCh)
		if s.ctlServer != nil {
			s.ctlServer.Stop()
		}
		grace := 350 * time.Millisecond
		if fast {
			grace = 200 * time.Millisecond
		}
		if s.workerCtlSock != "" {
			_, _ = s.workerRPCTimeout(map[string]any{"op": "quit"}, 180*time.Millisecond)
		}
		var wg sync.WaitGroup
		if s.previewCmd != nil && s.previewCmd.Process != nil {
			wg.Add(1)
			go func() {
				defer wg.Done()
				manager.ReapProcessGroup(s.previewCmd.Process.Pid, s.previewCmd.Process.Pid, s.previewDone, grace)
			}()
		}
		if s.workerCmd != nil && s.workerCmd.Process != nil {
			wg.Add(1)
			go func() {
				defer wg.Done()
				manager.ReapProcessGroup(s.workerCmd.Process.Pid, s.workerCmd.Process.Pid, s.workerDone, grace)
			}()
		}
		wg.Wait()
		if s.logBus != nil {
			s.logBus.Close()
		}
		if s.Sandbox != nil {
			s.Sandbox.Cleanup()
		}
		for _, f := range []string{s.shmPath, s.workerCtlSock, s.webviewSock, fmt.Sprintf("/tmp/%s_commandPipe", s.pipeSockName)} {
			if f != "" {
				_ = os.Remove(f)
			}
		}
	})
}

// --- helpers ---

func ensureAdhocPreviewer(rtBinDir, stateDir string) (string, error) {
	standalone := filepath.Join(rtBinDir, "hapsim-engine")
	if isExec(standalone) {
		return standalone, nil
	}
	src := filepath.Join(rtBinDir, "Previewer")
	st, err := os.Stat(src)
	if err != nil {
		return "", fmt.Errorf("engine binary not found in %s", rtBinDir)
	}
	tag := fmt.Sprintf("%d_%d", st.Size(), st.ModTime().Unix())
	dst := filepath.Join(stateDir, "runtime", "Previewer_adhoc_"+tag)
	if isExec(dst) {
		return dst, nil
	}
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return "", err
	}
	tmp := dst + ".tmp"
	if err := copyBinFile(src, tmp); err != nil {
		return "", err
	}
	_ = os.Chmod(tmp, 0o755)
	_ = exec.Command("install_name_tool", "-add_rpath", rtBinDir, tmp).Run()
	if err := exec.Command("codesign", "--force", "--sign", "-", tmp).Run(); err != nil {
		_ = os.Remove(tmp)
		return "", fmt.Errorf("codesign Previewer_adhoc: %w", err)
	}
	if err := os.Rename(tmp, dst); err != nil {
		return "", err
	}
	// Prune obsolete Previewer_adhoc_* copies from previous runtime versions.
	if entries, rerr := os.ReadDir(filepath.Dir(dst)); rerr == nil {
		base := filepath.Base(dst)
		for _, e := range entries {
			if strings.HasPrefix(e.Name(), "Previewer_adhoc_") && e.Name() != base {
				_ = os.Remove(filepath.Join(filepath.Dir(dst), e.Name()))
			}
		}
	}
	return dst, nil
}

func findBridgeDylib(root string) string {
	if env := os.Getenv("HAPSIM_BRIDGE_DYLIB"); env != "" && fileExists(env) {
		return env
	}
	cands := []string{
		filepath.Join(root, "native", "bridge", "libhapsim_bridge.dylib"),
		filepath.Join(root, "native", "bridge", "build", "libhapsim_bridge.dylib"),
	}
	if rt := hr.FindRuntimeDir(root); rt != "" {
		cands = append(cands,
			filepath.Join(rt, "lib", "libhapsim_bridge.dylib"),
			filepath.Join(rt, "bin", "libhapsim_bridge.dylib"),
			filepath.Join(rt, "libhapsim_bridge.dylib"),
		)
	}
	for _, c := range cands {
		if fileExists(c) {
			return c
		}
	}
	return ""
}

func sanitizeASCIIAppName(s string) string {
	var sb strings.Builder
	for _, r := range s {
		if (r >= 'a' && r <= 'z') || (r >= 'A' && r <= 'Z') || (r >= '0' && r <= '9') || r == '_' || r == '.' || r == '-' {
			sb.WriteRune(r)
		} else {
			sb.WriteByte('_')
		}
		if sb.Len() >= 64 {
			break
		}
	}
	if sb.Len() == 0 {
		return "HapSim"
	}
	return sb.String()
}

func copyBinFile(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o755)
	if err != nil {
		return err
	}
	_, err = io.Copy(out, in)
	if cerr := out.Close(); err == nil {
		err = cerr
	}
	return err
}

func fileExists(p string) bool {
	st, err := os.Stat(p)
	return err == nil && !st.IsDir()
}

func fileExistsOrSock(p string) bool {
	_, err := os.Stat(p)
	return err == nil
}

func isExec(p string) bool {
	st, err := os.Stat(p)
	return err == nil && !st.IsDir() && st.Mode()&0o111 != 0
}

func appendUniqueStr(s []string, v string) []string {
	for _, x := range s {
		if x == v {
			return s
		}
	}
	return append(s, v)
}

func firstNonEmpty(vals ...string) string {
	for _, v := range vals {
		if v != "" {
			return v
		}
	}
	return ""
}

func bool01(b bool) string {
	if b {
		return "1"
	}
	return "0"
}

func boolStr(b bool, t, f string) string {
	if b {
		return t
	}
	return f
}
