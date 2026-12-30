package runtime

import (
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	goruntime "runtime"
	"sort"
	"strings"
)

// PlatformTag returns canonical "<os>-<arch>" tag (e.g. "darwin-arm64", "linux-arm64").
func PlatformTag() string {
	osPart := goruntime.GOOS
	archPart := goruntime.GOARCH
	if archPart == "aarch64" {
		archPart = "arm64"
	}
	if archPart == "x86_64" {
		archPart = "amd64"
	}
	return osPart + "-" + archPart
}

// RepoRoot discovers the hapsim repository root relative to the running binary or CWD.
func RepoRoot() string {
	if env := os.Getenv("HAPSIM_ROOT"); env != "" {
		if abs, err := filepath.Abs(expandHome(env)); err == nil && isRepoRoot(abs) {
			return abs
		}
	}
	if exe, err := os.Executable(); err == nil {
		if realExe, err := filepath.EvalSymlinks(exe); err == nil {
			exe = realExe
		}
		dir := filepath.Dir(exe)
		for i := 0; i < 6; i++ {
			if isRepoRoot(dir) {
				return dir
			}
			parent := filepath.Dir(dir)
			if parent == dir {
				break
			}
			dir = parent
		}
	}
	if cwd, err := os.Getwd(); err == nil {
		dir := cwd
		for i := 0; i < 6; i++ {
			if isRepoRoot(dir) {
				return dir
			}
			parent := filepath.Dir(dir)
			if parent == dir {
				break
			}
			dir = parent
		}
		return cwd
	}
	return "."
}

func isRepoRoot(dir string) bool {
	if fileExists(filepath.Join(dir, "go", "go.mod")) {
		return true
	}
	if dirExists(filepath.Join(dir, "polyfills")) && dirExists(filepath.Join(dir, "native")) {
		return true
	}
	return false
}

// StateDir returns hapsim's persistent state directory (HAPSIM_STATE_DIR or <root>/work).
func StateDir(root string) string {
	if env := os.Getenv("HAPSIM_STATE_DIR"); env != "" {
		if abs, err := filepath.Abs(expandHome(env)); err == nil {
			return abs
		}
	}
	if root == "" {
		root = RepoRoot()
	}
	return filepath.Join(root, "work")
}

// RuntimeSearchPaths returns the zero-IDE ordered search list for standalone runtime bundles.
func RuntimeSearchPaths(root string) []string {
	if root == "" {
		root = RepoRoot()
	}
	tag := PlatformTag()
	var cands []string
	if envRT := os.Getenv("HAPSIM_RUNTIME_DIR"); envRT != "" {
		if abs, err := filepath.Abs(expandHome(envRT)); err == nil {
			cands = append(cands, abs)
		}
	}
	cands = append(cands, filepath.Join(root, "work", "runtime", tag))
	if home, err := os.UserHomeDir(); err == nil {
		cands = append(cands, filepath.Join(home, ".hapsim", "runtime", tag))
	}
	seen := make(map[string]struct{}, len(cands))
	out := make([]string, 0, len(cands))
	for _, p := range cands {
		if _, ok := seen[p]; !ok {
			seen[p] = struct{}{}
			out = append(out, p)
		}
	}
	return out
}

// FindRuntimeDir returns the first existing non-empty standalone runtime directory.
func FindRuntimeDir(root string) string {
	for _, cand := range RuntimeSearchPaths(root) {
		entries, err := os.ReadDir(cand)
		if err == nil && len(entries) > 0 {
			return cand
		}
	}
	return ""
}

func runtimeSubdirs(rtDir string) []string {
	if rtDir == "" {
		return nil
	}
	subs := []string{"bin", "lib", filepath.Join("common", "bin"), ""}
	var out []string
	seen := make(map[string]struct{})
	for _, s := range subs {
		d := rtDir
		if s != "" {
			d = filepath.Join(rtDir, s)
		}
		if dirExists(d) {
			if _, ok := seen[d]; !ok {
				seen[d] = struct{}{}
				out = append(out, d)
			}
		}
	}
	return out
}

// FindEngineBinDir locates the directory containing hapsim-engine or Previewer.
func FindEngineBinDir(root string) string {
	if root == "" {
		root = RepoRoot()
	}
	for _, envKey := range []string{"HAPSIM_PREVIEWER_BIN_DIR", "HAPSIM_ENGINE_BIN_DIR"} {
		if v := os.Getenv(envKey); v != "" {
			p, err := filepath.Abs(expandHome(v))
			if err == nil && hasAnyFile(p, "hapsim-engine", "Previewer") {
				return p
			}
		}
	}
	rtDir := FindRuntimeDir(root)
	for _, d := range runtimeSubdirs(rtDir) {
		if hasAnyFile(d, "hapsim-engine", "Previewer") {
			return d
		}
	}
	localEngine := filepath.Join(root, "runtime", "hapsim_engine", "build")
	if hasAnyFile(localEngine, "hapsim-engine", "Previewer") {
		return localEngine
	}
	return ""
}

// FindEngineLibDirs returns all library search directories inside the standalone runtime bundle.
func FindEngineLibDirs(root string) []string {
	if root == "" {
		root = RepoRoot()
	}
	rtDir := FindRuntimeDir(root)
	dirs := runtimeSubdirs(rtDir)
	seen := make(map[string]struct{}, len(dirs))
	for _, d := range dirs {
		seen[d] = struct{}{}
	}
	for _, envKey := range []string{"HAPSIM_PREVIEWER_BIN_DIR", "HAPSIM_ENGINE_BIN_DIR"} {
		if v := os.Getenv(envKey); v != "" {
			if p, err := filepath.Abs(expandHome(v)); err == nil && dirExists(p) {
				if _, ok := seen[p]; !ok {
					seen[p] = struct{}{}
					dirs = append(dirs, p)
				}
			}
		}
	}
	return dirs
}

// FindRustWorker locates the native Rust hapsim-worker binary if built.
func FindRustWorker(root string) string {
	if root == "" {
		root = RepoRoot()
	}
	if env := os.Getenv("HAPSIM_WORKER_BIN"); env != "" {
		if abs, err := filepath.Abs(expandHome(env)); err == nil && isExecutable(abs) {
			return abs
		}
	}
	cands := []string{
		filepath.Join(root, "rust", "target", "release", "hapsim-worker"),
		filepath.Join(root, "bin", "hapsim-worker"),
		filepath.Join(root, "rust", "target", "debug", "hapsim-worker"),
	}
	for _, c := range cands {
		if isExecutable(c) {
			return c
		}
	}
	return ""
}

// FindTool locates a standalone build/packaging tool (es2abc, restool, zig, go, cargo).
func FindTool(name, root string) string {
	if root == "" {
		root = RepoRoot()
	}
	envKey := "HAPSIM_" + strings.ToUpper(strings.ReplaceAll(name, "-", "_"))
	if v := os.Getenv(envKey); v != "" {
		if abs, err := filepath.Abs(expandHome(v)); err == nil && isExecutable(abs) {
			return abs
		}
	}
	home, _ := os.UserHomeDir()
	cands := []string{
		filepath.Join(root, "work", "tools", name),
		filepath.Join(root, "work", "tools", "bin", name),
	}
	if home != "" {
		cands = append(cands, filepath.Join(home, ".hapsim", "tools", name))
	}
	if rtDir := FindRuntimeDir(root); rtDir != "" {
		cands = append(cands,
			filepath.Join(rtDir, "tools", name),
			filepath.Join(rtDir, "bin", name),
			filepath.Join(rtDir, name),
		)
	}
	for _, c := range cands {
		if isExecutable(c) {
			return c
		}
	}
	if lp, err := exec.LookPath(name); err == nil {
		return lp
	}
	return ""
}

type FileInfo struct {
	Present bool   `json:"present"`
	Path    string `json:"path,omitempty"`
	Bytes   int64  `json:"bytes"`
}

func makeFileInfo(p string) FileInfo {
	if p == "" {
		return FileInfo{Present: false}
	}
	st, err := os.Stat(p)
	if err != nil || st.IsDir() {
		return FileInfo{Present: false}
	}
	return FileInfo{Present: true, Path: p, Bytes: st.Size()}
}

type RuntimeStatus struct {
	OK                 bool           `json:"ok"`
	Platform           string         `json:"platform"`
	Ready              bool           `json:"ready"`
	RuntimeDir         string         `json:"runtime_dir"`
	ExpectedRuntimeDir string         `json:"expected_runtime_dir"`
	SearchOrder        []string       `json:"search_order"`
	EngineBinDir       string         `json:"engine_bin_dir"`
	RustWorker         FileInfo       `json:"rust_worker"`
	Components         map[string]any `json:"components"`
	Missing            []string       `json:"missing"`
}

// InspectStatus checks all standalone runtime components with zero IDE/SDK paths.
func InspectStatus(root string) *RuntimeStatus {
	if root == "" {
		root = RepoRoot()
	}
	tag := PlatformTag()
	isMac := goruntime.GOOS == "darwin"
	libExt := ".so"
	if isMac {
		libExt = ".dylib"
	}

	searchPaths := RuntimeSearchPaths(root)
	rtDir := FindRuntimeDir(root)
	expectedRT := filepath.Join(root, "work", "runtime", tag)
	rtDirs := FindEngineLibDirs(root)
	if rtDir != "" {
		for _, sub := range []string{"data", "share", "fonts"} {
			ex := filepath.Join(rtDir, sub)
			if dirExists(ex) {
				rtDirs = appendUnique(rtDirs, ex)
			}
		}
	}

	// 1. Core ArkUI / ArkJS engine
	engineBinDir := FindEngineBinDir(root)
	engSearch := rtDirs
	if engineBinDir != "" {
		engSearch = []string{engineBinDir}
	}
	engineBin := findFirstFile(engSearch, "hapsim-engine", "Previewer")
	arkDirs := append([]string{}, rtDirs...)
	bridgeBuild := filepath.Join(root, "native", "bridge", "build")
	if dirExists(bridgeBuild) {
		arkDirs = appendUnique(arkDirs, bridgeBuild)
	}
	engineBinInfo := makeFileInfo(engineBin)
	arkInfo := makeFileInfo(findFirstFile(arkDirs, "libark_jsruntime"+libExt))
	aceInfo := makeFileInfo(findFirstFile(rtDirs, "libace_compatible"+libExt))
	simInfo := makeFileInfo(findFirstFile(rtDirs, "libability_simulator"+libExt))
	napiInfo := makeFileInfo(findFirstFile(rtDirs, "libace_napi"+libExt))
	engineOK := engineBinInfo.Present && (arkInfo.Present || aceInfo.Present)

	// 2. Graphics
	gfxDirs := append([]string{}, rtDirs...)
	if !isMac {
		for _, sysDir := range []string{"/usr/lib/aarch64-linux-gnu/mali", "/usr/lib/aarch64-linux-gnu", "/usr/lib64"} {
			if dirExists(sysDir) {
				gfxDirs = appendUnique(gfxDirs, sysDir)
			}
		}
	}
	eglLib := findFirstFile(gfxDirs, "libEGL"+libExt, "libEGL.so.1")
	glesLib := findFirstFile(gfxDirs, "libGLESv2"+libExt, "libGLESv2.so.2")
	gfxBackend := "angle-metal"
	if !isMac {
		if strings.Contains(eglLib, "mali") {
			gfxBackend = "mali-egl"
		} else {
			gfxBackend = "mesa-egl"
		}
	}
	gfxOK := eglLib != "" && glesLib != ""

	// 3. ICU & Fonts
	icuFile := findFirstGlob(rtDirs, "icudt*.dat")
	fontsDir := ""
	fontCount := 0
	if rtDir != "" {
		for _, cand := range []string{filepath.Join(rtDir, "fonts"), filepath.Join(rtDir, "share", "fonts")} {
			if dirExists(cand) {
				fontsDir = cand
				_ = filepath.WalkDir(cand, func(p string, d os.DirEntry, err error) error {
					if err != nil || d.IsDir() {
						return nil
					}
					ext := strings.ToLower(filepath.Ext(p))
					if ext == ".ttf" || ext == ".otf" || ext == ".ttc" {
						fontCount++
					}
					return nil
				})
				break
			}
		}
	}
	fontConfig := findFirstGlob(rtDirs, "fontconfig*.json")
	i18nOK := icuFile != "" && fontCount > 0

	// 4. Standalone Polyfills
	pfDir := filepath.Join(root, "polyfills")
	if env := os.Getenv("HAPSIM_POLYFILL_DIR"); env != "" {
		if abs, err := filepath.Abs(expandHome(env)); err == nil {
			pfDir = abs
		}
	}
	pfABC := filepath.Join(pfDir, "build", "hapsim_polyfill.abc")
	pfMock := filepath.Join(pfDir, "mock-config.json")
	pfModules := 0
	pfStandalone := true
	forbiddenMarker := "jsMock" + "Hmos"
	if raw, err := os.ReadFile(pfMock); err == nil {
		if strings.Contains(string(raw), forbiddenMarker) {
			pfStandalone = false
		}
		var parsed map[string]any
		if json.Unmarshal(raw, &parsed) == nil {
			pfModules = len(parsed)
		} else {
			pfStandalone = false
		}
	}
	pfOK := fileExists(pfABC) && fileExists(pfMock) && pfModules > 0 && pfStandalone

	// 5. Native Host Libs + Rust Worker
	var winLib, elfLib, bridgeLib string
	if isMac {
		winLib = filepath.Join(root, "native", "window", "libhapsim_window.dylib")
		elfLib = findFirstFile([]string{filepath.Join(root, "native", "elf"), filepath.Join(root, "native", "elf", "build")}, "libhapsim_elf.dylib")
		bridgeLib = findFirstFile([]string{filepath.Join(root, "native", "bridge"), filepath.Join(root, "native", "bridge", "build")}, "libhapsim_bridge.dylib")
	} else {
		winLib = filepath.Join(root, "linux", "native", "build", "libhapsim_display_linux.so")
		elfLib = findFirstFile([]string{filepath.Join(root, "native", "elf"), filepath.Join(root, "native", "elf", "build")}, "libhapsim_elf.so")
		bridgeLib = findFirstFile([]string{filepath.Join(root, "linux", "native", "build")}, "libhapsim_engine_linux.so")
	}
	nativeOK := fileExists(winLib) && elfLib != ""
	rustWorkerInfo := makeFileInfo(FindRustWorker(root))

	// 6. Tools
	toolsMap := map[string]FileInfo{
		"es2abc":  makeFileInfo(FindTool("es2abc", root)),
		"restool": makeFileInfo(FindTool("restool", root)),
		"zig":     makeFileInfo(FindTool("zig", root)),
		"go":      makeFileInfo(FindTool("go", root)),
		"cargo":   makeFileInfo(FindTool("cargo", root)),
	}

	missing := []string{}
	if !engineOK {
		missing = append(missing, "ArkUI/ArkJS engine binary & core libs (work/runtime/<os>-arm64/)")
	}
	if !gfxOK {
		missing = append(missing, fmt.Sprintf("Open-source EGL/GLESv2 (%s)", gfxBackend))
	}
	if !i18nOK {
		missing = append(missing, "ICU icudt72l.dat & open-source CJK fonts")
	}
	if !pfOK {
		missing = append(missing, "Standalone polyfills/build/hapsim_polyfill.abc")
	}
	if !nativeOK {
		missing = append(missing, "Native host libs (run `./hapsim build`)")
	}

	return &RuntimeStatus{
		OK:                 true,
		Platform:           tag,
		Ready:              len(missing) == 0,
		RuntimeDir:         rtDir,
		ExpectedRuntimeDir: expectedRT,
		SearchOrder:        searchPaths,
		EngineBinDir:       engineBinDir,
		RustWorker:         rustWorkerInfo,
		Components: map[string]any{
			"engine": map[string]any{
				"ok":                   engineOK,
				"engine_binary":        engineBinInfo,
				"libark_jsruntime":     arkInfo,
				"libace_compatible":    aceInfo,
				"libability_simulator": simInfo,
				"libace_napi":          napiInfo,
			},
			"graphics": map[string]any{
				"ok":        gfxOK,
				"backend":   gfxBackend,
				"libEGL":    makeFileInfo(eglLib),
				"libGLESv2": makeFileInfo(glesLib),
			},
			"i18n_fonts": map[string]any{
				"ok":         i18nOK,
				"icu_data":   makeFileInfo(icuFile),
				"fonts_dir":  fontsDir,
				"font_files": fontCount,
				"fontconfig": makeFileInfo(fontConfig),
			},
			"polyfills": map[string]any{
				"ok":           pfOK,
				"abc":          makeFileInfo(pfABC),
				"mock_config":  makeFileInfo(pfMock),
				"module_count": pfModules,
				"standalone":   pfStandalone,
			},
			"native_host": map[string]any{
				"ok":                   nativeOK,
				"display_lib":          makeFileInfo(winLib),
				"elf_lib":              makeFileInfo(elfLib),
				"bridge_or_engine_lib": makeFileInfo(bridgeLib),
				"rust_worker":          rustWorkerInfo,
			},
			"tools": toolsMap,
		},
		Missing: missing,
	}
}

func fmtSize(n int64) string {
	if n >= 1024*1024 {
		return fmt.Sprintf("%.1f MB", float64(n)/(1024*1024))
	}
	if n >= 1024 {
		return fmt.Sprintf("%.1f KB", float64(n)/1024)
	}
	return fmt.Sprintf("%d B", n)
}

// FormatStatus prints a clean human-readable status report matching `hapsim runtime status`.
func FormatStatus(st *RuntimeStatus) string {
	var sb strings.Builder
	rtShow := st.RuntimeDir
	if rtShow == "" {
		rtShow = "(not installed)"
	}
	overall := "INCOMPLETE"
	if st.Ready {
		overall = "READY"
	}
	fmt.Fprintf(&sb, "hapsim v2 Go+Rust standalone runtime status (%s)\n", st.Platform)
	fmt.Fprintf(&sb, "  runtime_dir : %s\n", rtShow)
	fmt.Fprintf(&sb, "  expected    : %s\n", st.ExpectedRuntimeDir)
	fmt.Fprintf(&sb, "  search_order: %s\n", strings.Join(st.SearchOrder, " -> "))
	fmt.Fprintf(&sb, "  overall     : %s\n\n", overall)

	mark := func(ok bool) string {
		if ok {
			return "[OK]  "
		}
		return "[MISS]"
	}
	printFile := func(label string, fi FileInfo) {
		if fi.Present {
			fmt.Fprintf(&sb, "         - %-22s: %s (%s)\n", label, fi.Path, fmtSize(fi.Bytes))
		} else {
			fmt.Fprintf(&sb, "         - %-22s: missing\n", label)
		}
	}

	eng := st.Components["engine"].(map[string]any)
	fmt.Fprintf(&sb, "%s 1. OpenHarmony ArkUI / ArkJS Engine\n", mark(eng["ok"].(bool)))
	for _, k := range []string{"engine_binary", "libark_jsruntime", "libace_compatible", "libability_simulator", "libace_napi"} {
		printFile(k, eng[k].(FileInfo))
	}

	gfx := st.Components["graphics"].(map[string]any)
	fmt.Fprintf(&sb, "%s 2. Graphics EGL/GLESv2 (%s)\n", mark(gfx["ok"].(bool)), gfx["backend"].(string))
	printFile("libEGL", gfx["libEGL"].(FileInfo))
	printFile("libGLESv2", gfx["libGLESv2"].(FileInfo))

	i18n := st.Components["i18n_fonts"].(map[string]any)
	fmt.Fprintf(&sb, "%s 3. ICU & Open-Source CJK Fonts\n", mark(i18n["ok"].(bool)))
	printFile("icu_data", i18n["icu_data"].(FileInfo))
	fdir := i18n["fonts_dir"].(string)
	if fdir == "" {
		fdir = "missing"
	}
	fmt.Fprintf(&sb, "         - %-22s: %s (%d font files)\n", "fonts", fdir, i18n["font_files"].(int))
	printFile("fontconfig", i18n["fontconfig"].(FileInfo))

	pf := st.Components["polyfills"].(map[string]any)
	fmt.Fprintf(&sb, "%s 4. Standalone Polyfills (zero proprietary mock .abc)\n", mark(pf["ok"].(bool)))
	printFile("hapsim_polyfill.abc", pf["abc"].(FileInfo))
	fmt.Fprintf(&sb, "         - %-22s: %d modules (standalone=%v)\n", "mock-config.json", pf["module_count"].(int), pf["standalone"].(bool))

	nh := st.Components["native_host"].(map[string]any)
	fmt.Fprintf(&sb, "%s 5. Native Host Components\n", mark(nh["ok"].(bool)))
	printFile("display_lib", nh["display_lib"].(FileInfo))
	printFile("elf_lib", nh["elf_lib"].(FileInfo))
	printFile("bridge_or_engine_lib", nh["bridge_or_engine_lib"].(FileInfo))
	if st.RustWorker.Present {
		printFile("rust_worker", st.RustWorker)
	} else {
		fmt.Fprintf(&sb, "         - %-22s: not built yet (optional: cargo build --release in rust/)\n", "rust_worker")
	}

	tl := st.Components["tools"].(map[string]FileInfo)
	sb.WriteString("  [INFO] 6. Standalone Build Tools (optional at runtime)\n")
	for _, k := range []string{"es2abc", "restool", "zig", "go", "cargo"} {
		fi := tl[k]
		if fi.Present {
			fmt.Fprintf(&sb, "         - %-22s: %s\n", k, fi.Path)
		} else {
			fmt.Fprintf(&sb, "         - %-22s: not installed\n", k)
		}
	}

	if len(st.Missing) > 0 {
		sb.WriteString("\nNext steps to complete standalone runtime:\n")
		for _, m := range st.Missing {
			fmt.Fprintf(&sb, "  * %s\n", m)
		}
	}
	return strings.TrimRight(sb.String(), "\n")
}

// --- helpers ---

func expandHome(p string) string {
	if strings.HasPrefix(p, "~/") {
		if h, err := os.UserHomeDir(); err == nil {
			return filepath.Join(h, p[2:])
		}
	}
	return p
}

func fileExists(p string) bool {
	st, err := os.Stat(p)
	return err == nil && !st.IsDir()
}

func dirExists(p string) bool {
	st, err := os.Stat(p)
	return err == nil && st.IsDir()
}

func isExecutable(p string) bool {
	st, err := os.Stat(p)
	if err != nil || st.IsDir() {
		return false
	}
	return st.Mode()&0o111 != 0
}

func hasAnyFile(dir string, names ...string) bool {
	for _, n := range names {
		if fileExists(filepath.Join(dir, n)) {
			return true
		}
	}
	return false
}

func findFirstFile(dirs []string, names ...string) string {
	for _, d := range dirs {
		for _, n := range names {
			p := filepath.Join(d, n)
			if fileExists(p) {
				return p
			}
		}
	}
	return ""
}

func findFirstGlob(dirs []string, pattern string) string {
	for _, d := range dirs {
		if !dirExists(d) {
			continue
		}
		matches, err := filepath.Glob(filepath.Join(d, pattern))
		if err != nil || len(matches) == 0 {
			continue
		}
		sort.Strings(matches)
		for _, m := range matches {
			if fileExists(m) {
				return m
			}
		}
	}
	return ""
}

func appendUnique(list []string, item string) []string {
	for _, x := range list {
		if x == item {
			return list
		}
	}
	return append(list, item)
}
