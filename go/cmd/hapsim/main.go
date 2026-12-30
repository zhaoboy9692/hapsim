package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"os/signal"
	"path/filepath"
	goruntime "runtime"
	"strconv"
	"strings"
	"syscall"
	"time"

	"hapsim/internal/control"
	"hapsim/internal/engine"
	"hapsim/internal/hap"
	"hapsim/internal/manager"
	hr "hapsim/internal/runtime"
)

const hapsimVersion = "2.0.0-go"

func printUsage() {
	fmt.Print(`Usage: hapsim [options] APP.hap | /dir/of/haps | APP.app
       hapsim inspect [--json] [--no-verify-checksum] [--extract DIR] TARGET
       hapsim unpack TARGET [-o DIR]
       hapsim runtime [status [--json] | path]
       hapsim ctl [list | apps | container BUNDLE | erase BUNDLE | --unix PATH CMD | PORT|@SEL CMD...]
       hapsim serve [--port 8080] [--bind 127.0.0.1] [--token TOK] [--device D] [--engine E] TARGET
       hapsim mcp [--apps DIR]... [--out DIR] [--max N] [--window]
       hapsim regress [--apps DIR] [--filter pkg1,pkg2] [--concurrency N] [--timeout 40s] [--dry-run] [--json]
       hapsim ps
       hapsim --version | -h | --help

Run options (multi-process isolated Go control plane + Rust/native worker):
  --device NAME|WxH[@scale]     phone (default), mate70, pura70, foldable, tablet, or WxH[@scale]
  --headless                    Run offscreen with no GUI window
  --display auto|cocoa|headless|shm|linux-native
  --window front|nofocus|background|minimized|hidden
  --float-on-top                Float simulator window above other macOS windows
  --appearance light|dark       Initial color appearance
  --control PORT|auto           Enable TCP loopback control channel
  --control-bind ADDR           Bind address for TCP control server (default 127.0.0.1)
  --control-unix PATH           Enable Unix domain socket control channel
  --engine auto|previewer|builtin
  --backend auto|rust|legacy    Worker backend (default: auto = zero-copy Go+Rust+SHM)
  --python                      Fallback to legacy v1 Python host runner
  --ability NAME                Launch a specific Ability instead of mainElement
  --slot NAME | --fresh         Select or reset persistent EL1/EL2 sandbox data slot
  --unpack                      Extract HAP/HSP modules into work/unpacked/<bundle>
  --shot FILE.png               Save first-frame PNG screenshot
  --exit-after-first-frame      Exit immediately after rendering first frame
  --shm-out PATH                Mirror BGRA framebuffer to HSHM/HFB1 shared file
  --quiet                       Suppress live terminal logs (still buffered for ctl logs)
  --raw-logs                    Include high-frequency RenderService debug spam
`)
}

func main() {
	manager.RaiseNofileLimit(65536)
	os.Exit(run(os.Args[1:]))
}

func run(args []string) int {
	if len(args) == 0 || args[0] == "-h" || args[0] == "--help" {
		printUsage()
		return 0
	}
	switch args[0] {
	case "--version", "-v", "version":
		fmt.Printf("hapsim %s (%s/%s, %s)\n", hapsimVersion, goruntime.GOOS, goruntime.GOARCH, goruntime.Version())
		return 0
	case "inspect":
		return cmdInspect(args[1:])
	case "unpack":
		return cmdUnpack(args[1:])
	case "runtime":
		return cmdRuntime(args[1:])
	case "ctl":
		return control.RunCtlCLI(args[1:], hr.StateDir(hr.RepoRoot()))
	case "ps":
		return control.RunCtlCLI([]string{"list"}, hr.StateDir(hr.RepoRoot()))
	case "serve":
		return cmdServe(args[1:])
	case "mcp":
		return cmdMCP(args[1:])
	case "regress":
		return cmdRegress(args[1:])
	default:
		return cmdRunApp(args)
	}
}

// reorderFlagsFirst moves GNU-style flags appearing after positional arguments before them
// so both `./hapsim --fresh app` and `./hapsim app --fresh --control 19000` work identically to argparse.
func reorderFlagsFirst(args []string, boolFlags map[string]bool) []string {
	var flags, pos []string
	for i := 0; i < len(args); i++ {
		a := args[i]
		if a == "--" {
			pos = append(pos, args[i+1:]...)
			break
		}
		if strings.HasPrefix(a, "-") && len(a) > 1 {
			flags = append(flags, a)
			if !strings.Contains(a, "=") {
				name := strings.TrimLeft(a, "-")
				if !boolFlags[name] && i+1 < len(args) {
					i++
					flags = append(flags, args[i])
				}
			}
		} else {
			pos = append(pos, a)
		}
	}
	return append(flags, pos...)
}

func cmdInspect(args []string) int {
	args = reorderFlagsFirst(args, map[string]bool{
		"json": true, "no-verify-checksum": true, "verify-checksum": true, "h": true, "help": true,
	})
	fs := flag.NewFlagSet("hapsim inspect", flag.ContinueOnError)
	asJSON := fs.Bool("json", false, "Emit full machine-readable JSON")
	noVerify := fs.Bool("no-verify-checksum", false, "Skip full PANDA Adler-32 verification")
	verifyFlag := fs.Bool("verify-checksum", true, "Verify full PANDA Adler-32 checksum")
	extractDir := fs.String("extract", "", "Also extract modules to DIR")
	if err := fs.Parse(args); err != nil {
		return 2
	}
	if fs.NArg() < 1 {
		fmt.Fprintln(os.Stderr, "usage: hapsim inspect [--json] [--no-verify-checksum] [--extract DIR] TARGET")
		return 2
	}
	verify := *verifyFlag && !*noVerify
	b, err := hap.ParseBundle(fs.Arg(0), hap.ParseOptions{VerifyChecksum: verify})
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	if *extractDir != "" {
		if _, err := hap.ExtractBundle(b, *extractDir, false); err != nil {
			fmt.Fprintf(os.Stderr, "error extracting: %v\n", err)
			return 1
		}
	}
	if *asJSON {
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "  ")
		enc.SetEscapeHTML(false)
		_ = enc.Encode(b)
	} else {
		fmt.Println(hap.FormatInspectSummary(b))
	}
	return 0
}

func cmdUnpack(args []string) int {
	fs := flag.NewFlagSet("hapsim unpack", flag.ContinueOnError)
	outDir := fs.String("o", "", "Destination directory")
	if err := fs.Parse(args); err != nil {
		return 2
	}
	if fs.NArg() < 1 {
		fmt.Fprintln(os.Stderr, "usage: hapsim unpack TARGET [-o DIR]")
		return 2
	}
	b, err := hap.ParseBundle(fs.Arg(0), hap.ParseOptions{VerifyChecksum: false})
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	dst := *outDir
	if dst == "" {
		dst = filepath.Join(hr.StateDir(hr.RepoRoot()), "unpacked", b.BundleName)
	}
	res, err := hap.ExtractBundle(b, dst, true)
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	fmt.Printf("unpacked %s (%d modules) -> %s\n", b.BundleName, len(b.Modules), res)
	return 0
}

func cmdRuntime(args []string) int {
	root := hr.RepoRoot()
	action := "status"
	rest := args
	if len(args) > 0 && !strings.HasPrefix(args[0], "-") {
		action = args[0]
		rest = args[1:]
	}
	switch action {
	case "path":
		rt := hr.FindRuntimeDir(root)
		if rt == "" {
			fmt.Println(filepath.Join(root, "work", "runtime", hr.PlatformTag()))
			return 1
		}
		fmt.Println(rt)
		return 0
	case "status":
		fs := flag.NewFlagSet("hapsim runtime status", flag.ContinueOnError)
		asJSON := fs.Bool("json", false, "Emit machine-readable JSON")
		if err := fs.Parse(rest); err != nil {
			return 2
		}
		st := hr.InspectStatus(root)
		if *asJSON {
			enc := json.NewEncoder(os.Stdout)
			enc.SetIndent("", "  ")
			enc.SetEscapeHTML(false)
			_ = enc.Encode(st)
		} else {
			fmt.Println(hr.FormatStatus(st))
		}
		if st.Ready {
			return 0
		}
		return 1
	default:
		fmt.Fprintf(os.Stderr, "unknown runtime subcommand: %s (expected status|path)\n", action)
		return 2
	}
}

func cmdRunApp(args []string) int {
	args = reorderFlagsFirst(args, map[string]bool{
		"headless": true, "float-on-top": true, "python": true, "fresh": true,
		"unpack": true, "exit-after-first-frame": true, "quiet": true, "raw-logs": true,
		"h": true, "help": true,
	})
	fs := flag.NewFlagSet("hapsim", flag.ContinueOnError)
	device := fs.String("device", "phone", "Device profile")
	headless := fs.Bool("headless", false, "Run offscreen with no GUI window")
	display := fs.String("display", "auto", "Display backend")
	windowMode := fs.String("window", "front", "Window mode")
	floatOnTop := fs.Bool("float-on-top", false, "Float window on top")
	appearance := fs.String("appearance", "light", "Color appearance")
	controlSpec := fs.String("control", "", "TCP control port or 'auto'")
	controlBind := fs.String("control-bind", "127.0.0.1", "TCP control bind address")
	controlUnix := fs.String("control-unix", "", "Unix domain socket control path")
	engineName := fs.String("engine", "auto", "Runtime engine")
	backend := fs.String("backend", "auto", "Worker backend (auto|rust|legacy)")
	usePython := fs.Bool("python", false, "Fallback to legacy v1 Python host runner")
	ability := fs.String("ability", "", "Override entry ability")
	slot := fs.String("slot", "", "Sandbox slot name")
	fresh := fs.Bool("fresh", false, "Reset sandbox slot")
	unpack := fs.Bool("unpack", false, "Unpack bundle before launch")
	shot := fs.String("shot", "", "Save first-frame PNG")
	exitFF := fs.Bool("exit-after-first-frame", false, "Exit immediately after first frame")
	shmOut := fs.String("shm-out", "", "Shared framebuffer output path")
	quiet := fs.Bool("quiet", false, "Suppress live terminal log output")
	rawLogs := fs.Bool("raw-logs", false, "Print raw RenderService debug logs")
	if err := fs.Parse(args); err != nil {
		return 2
	}
	if fs.NArg() < 1 {
		fmt.Fprintln(os.Stderr, "error: missing target (.hap/.hsp/.app or directory)")
		return 2
	}

	ctlPort := -1
	if *controlSpec != "" {
		if strings.EqualFold(*controlSpec, "auto") {
			ctlPort = 0
		} else {
			p, err := strconv.Atoi(*controlSpec)
			if err != nil {
				fmt.Fprintf(os.Stderr, "error: invalid --control port %q\n", *controlSpec)
				return 2
			}
			ctlPort = p
		}
	}

	root := hr.RepoRoot()
	sigCh := make(chan os.Signal, 2)
	signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM, syscall.SIGHUP)
	defer signal.Stop(sigCh)

	// Default V2 path on macOS ARM64: 100% zero-Python Go + Rust hapsim-worker + SHM zero-copy!
	rustWorker := hr.FindRustWorker(root)
	canNativeZeroCopy := goruntime.GOOS == "darwin" &&
		!*usePython &&
		*backend != "legacy" &&
		*engineName != "builtin" &&
		os.Getenv("HAPSIM_FORCE_LEGACY") != "1" &&
		engine.WorkerSupportsPreviewerBridge(rustWorker) &&
		hr.FindEngineBinDir(root) != ""

	if canNativeZeroCopy {
		const restartExitCode = 75
		const maxAppRestarts = 5
		freshFlag := *fresh
		for restartAttempt := 0; restartAttempt <= maxAppRestarts; restartAttempt++ {
			code, err := engine.RunNativeSession(root, engine.NativeSessionConfig{
				Target:              fs.Arg(0),
				DeviceSpec:          *device,
				Headless:            *headless,
				WindowMode:          *windowMode,
				FloatOnTop:          *floatOnTop,
				Appearance:          *appearance,
				ControlPort:         ctlPort,
				ControlBind:         *controlBind,
				ControlUnix:         *controlUnix,
				Ability:             *ability,
				Slot:                *slot,
				Fresh:               freshFlag,
				Unpack:              *unpack,
				FirstShot:           *shot,
				ExitAfterFirstFrame: *exitFF,
				ShmOut:              *shmOut,
				Quiet:               *quiet,
				RawLogs:             *rawLogs,
			}, sigCh)
			if err != nil {
				fmt.Fprintf(os.Stderr, "[hapsim] native Go+Rust launch error: %v\n", err)
				return 1
			}
			if code == restartExitCode && !*exitFF && restartAttempt < maxAppRestarts {
				fmt.Fprintf(os.Stderr, "[hapsim] app requested restartApp(); relaunching cleanly (%d/%d)...\n", restartAttempt+1, maxAppRestarts)
				freshFlag = false
				time.Sleep(250 * time.Millisecond)
				continue
			}
			return code
		}
		return 0
	}

	mgr := manager.NewManager(root)
	inst, err := mgr.Launch(manager.LaunchConfig{
		Target:              fs.Arg(0),
		Device:              *device,
		Headless:            *headless,
		Display:             *display,
		WindowMode:          *windowMode,
		FloatOnTop:          *floatOnTop,
		Appearance:          *appearance,
		ControlPort:         ctlPort,
		ControlBind:         *controlBind,
		ControlUnix:         *controlUnix,
		Engine:              *engineName,
		Backend:             "legacy",
		Ability:             *ability,
		Slot:                *slot,
		Fresh:               *fresh,
		Unpack:              *unpack,
		FirstShot:           *shot,
		ExitAfterFirstFrame: *exitFF,
		ShmOut:              *shmOut,
		Quiet:               *quiet,
		RawLogs:             *rawLogs,
		LogWriter:           os.Stderr,
	})
	if err != nil {
		fmt.Fprintf(os.Stderr, "[hapsim] launch error: %v\n", err)
		return 1
	}

	select {
	case <-inst.Done():
		code, crashSig := inst.Wait()
		inst.Stop(true)
		if crashSig != "" {
			fmt.Fprintf(os.Stderr, "[hapsim] worker exited with signal %s (code=%d)\n", crashSig, code)
		}
		return code
	case sig := <-sigCh:
		fmt.Fprintf(os.Stderr, "[hapsim] received %s; reaping worker process group...\n", sig)
		inst.Stop(true)
		return 0
	}
}

func cmdServe(args []string) int {
	args = reorderFlagsFirst(args, map[string]bool{
		"allow-insecure-remote": true, "fresh": true, "h": true, "help": true,
	})
	fs := flag.NewFlagSet("hapsim serve", flag.ContinueOnError)
	bind := fs.String("bind", "127.0.0.1", "HTTP bind address")
	port := fs.Int("port", 8080, "HTTP listen port")
	token := fs.String("token", "", "Bearer/query auth token")
	insecure := fs.Bool("allow-insecure-remote", false, "Allow non-loopback bind without token")
	device := fs.String("device", "phone", "Device profile")
	engine := fs.String("engine", "auto", "Runtime engine")
	appearance := fs.String("appearance", "light", "Color appearance")
	ability := fs.String("ability", "", "Override entry ability")
	fresh := fs.Bool("fresh", false, "Reset sandbox slot")
	if err := fs.Parse(args); err != nil {
		return 2
	}
	if fs.NArg() < 1 {
		fmt.Fprintln(os.Stderr, "usage: hapsim serve [--port 8080] [--bind 127.0.0.1] [--token TOK] TARGET")
		return 2
	}

	tmpDir, err := os.MkdirTemp("", "hapsim-serve-")
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	defer os.RemoveAll(tmpDir)
	shmPath := filepath.Join(tmpDir, "frame.hfb1")

	mgr := manager.NewManager(hr.RepoRoot())
	inst, err := mgr.Launch(manager.LaunchConfig{
		Target:      fs.Arg(0),
		Device:      *device,
		Headless:    true,
		Appearance:  *appearance,
		Engine:      *engine,
		Ability:     *ability,
		Fresh:       *fresh,
		ControlPort: 0,
		ShmOut:      shmPath,
		Quiet:       true,
	})
	if err != nil {
		fmt.Fprintf(os.Stderr, "[hapsim serve] launch failed: %v\n", err)
		return 1
	}
	defer inst.Stop(true)

	if err := control.WaitControlReady(inst.ControlPort, inst.ControlUnix, inst.Done(), 45*time.Second); err != nil {
		fmt.Fprintf(os.Stderr, "[hapsim serve] %v\n", err)
		return 1
	}

	ws, err := control.NewWebBridgeServer(control.ServeConfig{
		Bind:                *bind,
		Port:                *port,
		Token:               *token,
		AllowInsecureRemote: *insecure,
		ControlPort:         inst.ControlPort,
		ControlUnix:         inst.ControlUnix,
		ShmPath:             shmPath,
	})
	if err != nil {
		fmt.Fprintf(os.Stderr, "[hapsim serve] %v\n", err)
		return 2
	}
	actualPort, err := ws.Start()
	if err != nil {
		fmt.Fprintf(os.Stderr, "[hapsim serve] listen failed: %v\n", err)
		return 1
	}
	defer ws.Close()

	fmt.Fprintf(os.Stderr, "[hapsim serve] live at http://%s:%d/ (control=127.0.0.1:%d, shm=%s)\n", *bind, actualPort, inst.ControlPort, shmPath)

	sigCh := make(chan os.Signal, 2)
	signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM)
	defer signal.Stop(sigCh)

	select {
	case <-sigCh:
	case <-inst.Done():
	}
	return 0
}

type multiFlag []string

func (m *multiFlag) String() string { return strings.Join(*m, ",") }
func (m *multiFlag) Set(v string) error {
	*m = append(*m, v)
	return nil
}

func cmdMCP(args []string) int {
	fs := flag.NewFlagSet("hapsim mcp", flag.ContinueOnError)
	var apps multiFlag
	fs.Var(&apps, "apps", "Allowed directory containing HAP/HSP apps (repeatable)")
	outDir := fs.String("out", filepath.Join(hr.StateDir(hr.RepoRoot()), "mcp-out"), "Screenshot output dir")
	maxInst := fs.Int("max", 2, "Max concurrent instances")
	allowWin := fs.Bool("window", false, "Allow launching visible Mac windows")
	if err := fs.Parse(args); err != nil {
		return 2
	}

	mgr := manager.NewManager(hr.RepoRoot())
	srv := control.NewMCPServer(mgr, apps, *outDir, *maxInst, *allowWin)

	sigCh := make(chan os.Signal, 2)
	signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM)
	go func() {
		<-sigCh
		srv.CleanupAll()
		os.Exit(0)
	}()

	if err := srv.ServeStdio(os.Stdin, os.Stdout); err != nil {
		fmt.Fprintf(os.Stderr, "[hapsim mcp] error: %v\n", err)
		return 1
	}
	return 0
}

func cmdRegress(args []string) int {
	args = reorderFlagsFirst(args, map[string]bool{
		"headless": true, "dry-run": true, "json": true, "h": true, "help": true,
	})
	root := hr.RepoRoot()
	fs := flag.NewFlagSet("hapsim regress", flag.ContinueOnError)
	appsDir := fs.String("apps", filepath.Join(root, "work", "apps"), "Directory containing app bundle subdirs")
	filter := fs.String("filter", "", "Comma-separated bundle names or substrings to test")
	concurrency := fs.Int("concurrency", 2, "Concurrent isolated worker processes")
	timeout := fs.Duration("timeout", 40*time.Second, "Per-app startup timeout")
	settle := fs.Duration("settle", 4*time.Second, "Post-startup settle wait before screenshot")
	outDir := fs.String("out", filepath.Join(hr.StateDir(root), "regress-shots"), "Screenshot directory")
	headless := fs.Bool("headless", false, "Run workers headless instead of hidden GUI window")
	dryRun := fs.Bool("dry-run", false, "Only parse and validate target apps without launching")
	asJSON := fs.Bool("json", false, "Emit JSON report")
	if err := fs.Parse(args); err != nil {
		return 2
	}

	var targets []string
	if fs.NArg() > 0 {
		targets = fs.Args()
	} else if *filter != "" {
		want := strings.Split(*filter, ",")
		for _, pkg := range control.DefaultRegressBundles {
			p := filepath.Join(*appsDir, pkg)
			if _, err := os.Stat(p); err != nil {
				continue
			}
			for _, w := range want {
				w = strings.TrimSpace(w)
				if w != "" && strings.Contains(pkg, w) {
					targets = append(targets, p)
					break
				}
			}
		}
	}

	mgr := manager.NewManager(root)
	rep := control.RunRegress(mgr, control.RegressOptions{
		AppsDir:     *appsDir,
		Targets:     targets,
		Concurrency: *concurrency,
		Timeout:     *timeout,
		SettleWait:  *settle,
		OutDir:      *outDir,
		Headless:    *headless,
		DryRun:      *dryRun,
	})
	if *asJSON {
		enc := json.NewEncoder(os.Stdout)
		enc.SetIndent("", "  ")
		enc.SetEscapeHTML(false)
		_ = enc.Encode(rep)
	} else {
		fmt.Println(control.FormatRegressReport(rep))
	}
	if rep.Failed > 0 {
		return 1
	}
	return 0
}
