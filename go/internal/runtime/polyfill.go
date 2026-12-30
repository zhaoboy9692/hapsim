package runtime

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"hash/adler32"
	"io"
	"os"
	"path/filepath"
	"strings"
)

var (
	pandaMagic   = []byte("PANDA\x00\x00\x00")
	cfgSlotBegin = []byte("__HAPSIM_CFG_BEGIN__")
	cfgSlotEnd   = []byte("__HAPSIM_CFG_END__")
)

const CfgSlotCapacity = 32768

// PandaABCInfo summarizes a validated PANDA bytecode file.
type PandaABCInfo struct {
	Path         string `json:"path"`
	Size         int    `json:"size"`
	PandaVersion string `json:"panda_version"`
	Adler32Hex   string `json:"adler32"`
	Adler32OK    bool   `json:"adler32_ok"`
	HasCfgSlot   bool   `json:"has_cfg_slot"`
}

// VerifyPandaABC validates PANDA magic, header Adler-32 checksum, and presence of the 32KB config slot.
func VerifyPandaABC(abcPath string) (*PandaABCInfo, error) {
	data, err := os.ReadFile(abcPath)
	if err != nil {
		return nil, err
	}
	if len(data) < 60 || !bytes.Equal(data[:8], pandaMagic) {
		return nil, fmt.Errorf("%s is not a valid PANDA ABC", abcPath)
	}
	exp := binary.LittleEndian.Uint32(data[8:12])
	act := adler32.Checksum(data[12:])
	if exp != act {
		return nil, fmt.Errorf("%s Adler-32 mismatch: expected 0x%08x, got 0x%08x", abcPath, exp, act)
	}
	ver := fmt.Sprintf("%d.%d.%d.%d", data[12], data[13], data[14], data[15])
	hasSlot := bytes.Contains(data, cfgSlotBegin) && bytes.Contains(data, cfgSlotEnd)
	return &PandaABCInfo{
		Path:         abcPath,
		Size:         len(data),
		PandaVersion: ver,
		Adler32Hex:   fmt.Sprintf("0x%08x", act),
		Adler32OK:    true,
		HasCfgSlot:   hasSlot,
	}, nil
}

// PatchPolyfillABC injects pure-ASCII JSON config into the 32KB reserved slot inside prebuilt
// hapsim_polyfill.abc and updates the PANDA header Adler-32 checksum in ~1-2ms with zero tools.
func PatchPolyfillABC(prebuiltABC, outABC string, cfg map[string]any) (*PandaABCInfo, error) {
	buf, err := os.ReadFile(prebuiltABC)
	if err != nil {
		return nil, err
	}
	if len(buf) < 60 || !bytes.Equal(buf[:8], pandaMagic) {
		return nil, fmt.Errorf("%s is not a valid PANDA ABC", prebuiltABC)
	}

	if len(cfg) > 0 {
		bIdx := bytes.Index(buf, cfgSlotBegin)
		if bIdx < 0 {
			return nil, fmt.Errorf("%s missing runtime config slot begin marker", prebuiltABC)
		}
		bodyStart := bIdx + len(cfgSlotBegin)
		eRel := bytes.Index(buf[bodyStart:], cfgSlotEnd)
		if eRel < 0 {
			return nil, fmt.Errorf("%s missing runtime config slot end marker", prebuiltABC)
		}
		eIdx := bodyStart + eRel
		slotLen := eIdx - bodyStart
		if slotLen != CfgSlotCapacity {
			return nil, fmt.Errorf("%s unexpected runtime config slot size %d != %d", prebuiltABC, slotLen, CfgSlotCapacity)
		}
		payload, err := marshalASCIIJSON(cfg)
		if err != nil {
			return nil, err
		}
		if len(payload) > slotLen {
			return nil, fmt.Errorf("config payload (%d B) exceeds prebuilt ABC slot capacity (%d B)", len(payload), slotLen)
		}
		copy(buf[bodyStart:bodyStart+len(payload)], payload)
		for i := bodyStart + len(payload); i < eIdx; i++ {
			buf[i] = ' '
		}
		newSum := adler32.Checksum(buf[12:])
		binary.LittleEndian.PutUint32(buf[8:12], newSum)
	}

	if err := os.MkdirAll(filepath.Dir(outABC), 0o755); err != nil {
		return nil, err
	}
	if err := os.WriteFile(outABC, buf, 0o644); err != nil {
		return nil, err
	}
	return VerifyPandaABC(outABC)
}

// marshalASCIIJSON encodes v into compact pure-ASCII JSON (escaping non-ASCII runes as \uXXXX)
// so byte length inside the PANDA UTF-8/MUTF-8 string literal stays strictly invariant.
func marshalASCIIJSON(v any) ([]byte, error) {
	raw, err := json.Marshal(v)
	if err != nil {
		return nil, err
	}
	var out bytes.Buffer
	out.Grow(len(raw) + 32)
	for _, r := range string(raw) {
		if r < 0x80 {
			out.WriteByte(byte(r))
		} else if r <= 0xFFFF {
			fmt.Fprintf(&out, `\u%04x`, r)
		} else {
			// Surrogate pair for supplementary Unicode code points
			r1 := 0xD800 + ((r - 0x10000) >> 10)
			r2 := 0xDC00 + ((r - 0x10000) & 0x3FF)
			fmt.Fprintf(&out, `\u%04x\u%04x`, r1, r2)
		}
	}
	return out.Bytes(), nil
}

// ExtractBundleConfig extracts module.json metadata + appStartup tasks for polyfill injection.
func ExtractBundleConfig(entryDir string) map[string]any {
	mjPath := filepath.Join(entryDir, "module.json")
	raw, err := os.ReadFile(mjPath)
	if err != nil {
		return nil
	}
	var mj map[string]any
	if err := json.Unmarshal(raw, &mj); err != nil {
		return nil
	}
	app, _ := mj["app"].(map[string]any)
	mod, _ := mj["module"].(map[string]any)
	if app == nil {
		app = map[string]any{}
	}
	if mod == nil {
		mod = map[string]any{}
	}

	perms := []string{}
	if rp, ok := mod["requestPermissions"].([]any); ok {
		for _, item := range rp {
			if m, ok := item.(map[string]any); ok {
				if n, ok := m["name"].(string); ok && n != "" {
					perms = append(perms, n)
				}
			}
		}
	}
	var ab0 map[string]any
	if abs, ok := mod["abilities"].([]any); ok && len(abs) > 0 {
		ab0, _ = abs[0].(map[string]any)
	}

	rawLabel, _ := app["label"].(string)
	displayName := rawLabel
	if strings.HasPrefix(rawLabel, "$string:") {
		displayName = ""
	}

	appStartupTasks := []map[string]any{}
	if ref, _ := mod["appStartup"].(string); strings.HasPrefix(ref, "$profile:") {
		profName := strings.TrimSpace(strings.TrimPrefix(ref, "$profile:"))
		profPath := filepath.Join(entryDir, "resources", "base", "profile", profName+".json")
		if praw, perr := os.ReadFile(profPath); perr == nil {
			var sc map[string]any
			if json.Unmarshal(praw, &sc) == nil {
				if tasks, ok := sc["startupTasks"].([]any); ok {
					for _, t := range tasks {
						tm, ok := t.(map[string]any)
						if !ok {
							continue
						}
						if ex, _ := tm["excludeFromAutoStart"].(bool); ex {
							continue
						}
						waitMain := true
						if w, exists := tm["waitOnMainThread"]; exists {
							if wb, ok := w.(bool); ok {
								waitMain = wb
							}
						}
						deps := []string{}
						if ds, ok := tm["dependencies"].([]any); ok {
							for _, d := range ds {
								if s, ok := d.(string); ok {
									deps = append(deps, s)
								}
							}
						}
						name, _ := tm["name"].(string)
						srcEntry, _ := tm["srcEntry"].(string)
						ohmurl, _ := tm["ohmurl"].(string)
						appStartupTasks = append(appStartupTasks, map[string]any{
							"name":             name,
							"srcEntry":         srcEntry,
							"ohmurl":           ohmurl,
							"dependencies":     deps,
							"waitOnMainThread": waitMain,
						})
					}
				}
			}
		}
	}

	getInt := func(m map[string]any, k string, def int) int {
		if m == nil {
			return def
		}
		if f, ok := m[k].(float64); ok && f != 0 {
			return int(f)
		}
		return def
	}
	getStr := func(m map[string]any, k, def string) string {
		if m == nil {
			return def
		}
		if s, ok := m[k].(string); ok && s != "" {
			return s
		}
		return def
	}

	labelID := getInt(app, "labelId", 0)
	iconID := getInt(app, "iconId", 0)
	return map[string]any{
		"bundleName":      getStr(app, "bundleName", "com.hapsim.app"),
		"displayName":     displayName,
		"labelId":         labelID,
		"iconId":          iconID,
		"moduleLabelId":   getInt(ab0, "labelId", labelID),
		"moduleIconId":    getInt(ab0, "iconId", iconID),
		"vendor":          getStr(app, "vendor", "hapsim"),
		"versionCode":     getInt(app, "versionCode", 1000000),
		"versionName":     getStr(app, "versionName", "1.0.0"),
		"targetVersion":   getInt(app, "targetAPIVersion", 20),
		"moduleName":      getStr(mod, "name", "entry"),
		"mainElementName": getStr(mod, "mainElement", "EntryAbility"),
		"permissions":     perms,
		"appStartup":      appStartupTasks,
	}
}

// PrepareStandalonePolyfillDir builds a per-app standalone polyfill directory in ~2ms
// using prebuilt polyfills/build/hapsim_polyfill.abc (zero compiler/SDK dependency).
func PrepareStandalonePolyfillDir(root, outDir, entryDir string, width, height, density int) (string, *PandaABCInfo, error) {
	return PrepareStandalonePolyfillDirWithDevice(root, outDir, entryDir, width, height, density, nil)
}

// PrepareStandalonePolyfillDirWithDevice builds a per-app standalone polyfill directory in ~1-2ms
// and injects optional per-slot device identifiers (`serial`, `udid`, `ODID`, `oaid`) into the
// 32KB PANDA config slot + runtime-config.json.
func PrepareStandalonePolyfillDirWithDevice(root, outDir, entryDir string, width, height, density int, deviceOverride map[string]any) (string, *PandaABCInfo, error) {
	if root == "" {
		root = RepoRoot()
	}
	absOut, err := filepath.Abs(outDir)
	if err != nil {
		return "", nil, err
	}
	if err := os.MkdirAll(absOut, 0o755); err != nil {
		return "", nil, err
	}

	pfDir := filepath.Join(root, "polyfills")
	if env := os.Getenv("HAPSIM_POLYFILL_DIR"); env != "" {
		if abs, err := filepath.Abs(expandHome(env)); err == nil {
			pfDir = abs
		}
	}
	srcABC := filepath.Join(pfDir, "build", "hapsim_polyfill.abc")
	dstABC := filepath.Join(absOut, "hapsim_polyfill.abc")

	cfg := map[string]any{
		"width":   width,
		"height":  height,
		"density": density,
	}
	if entryDir != "" {
		if bcfg := ExtractBundleConfig(entryDir); bcfg != nil {
			cfg["bundle"] = bcfg
		}
	}
	if len(deviceOverride) > 0 {
		cfg["device"] = deviceOverride
	}

	info, err := PatchPolyfillABC(srcABC, dstABC, cfg)
	if err != nil {
		return "", nil, err
	}

	if srcMock := filepath.Join(pfDir, "mock-config.json"); fileExists(srcMock) {
		_ = copyFile(srcMock, filepath.Join(absOut, "mock-config.json"))
	}
	if cfgRaw, err := json.MarshalIndent(cfg, "", "  "); err == nil {
		_ = os.WriteFile(filepath.Join(absOut, "runtime-config.json"), append(cfgRaw, '\n'), 0o644)
	}
	if shsp := filepath.Join(pfDir, "build", "systemHsp"); dirExists(shsp) {
		_ = copyTree(shsp, filepath.Join(absOut, "systemHsp"))
	}
	return absOut, info, nil
}

// MergeMockConfig merges polyfills/mock-config.json into entryDir/mock-config.json.
func MergeMockConfig(root, entryDir string) (int, error) {
	if os.Getenv("HAPSIM_NO_POLYFILL") == "1" {
		return 0, nil
	}
	if root == "" {
		root = RepoRoot()
	}
	pfDir := filepath.Join(root, "polyfills")
	if env := os.Getenv("HAPSIM_POLYFILL_DIR"); env != "" {
		if abs, err := filepath.Abs(expandHome(env)); err == nil {
			pfDir = abs
		}
	}
	pfMockPath := filepath.Join(pfDir, "mock-config.json")
	pfRaw, err := os.ReadFile(pfMockPath)
	if err != nil {
		return 0, nil
	}
	var pfMock map[string]any
	if err := json.Unmarshal(pfRaw, &pfMock); err != nil {
		return 0, err
	}

	dstPath := filepath.Join(entryDir, "mock-config.json")
	merged := make(map[string]any, len(pfMock))
	if existingRaw, err := os.ReadFile(dstPath); err == nil {
		var existing map[string]any
		if json.Unmarshal(existingRaw, &existing) == nil {
			for k, v := range existing {
				merged[k] = v
			}
		}
	}
	for k, v := range pfMock {
		merged[k] = v
	}
	if fi, err := os.Lstat(dstPath); err == nil && fi.Mode()&os.ModeSymlink != 0 {
		_ = os.Remove(dstPath)
	}
	out, err := json.MarshalIndent(merged, "", "  ")
	if err != nil {
		return 0, err
	}
	if err := os.WriteFile(dstPath, out, 0o644); err != nil {
		return 0, err
	}
	return len(merged), nil
}

func copyFile(src, dst string) error {
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return err
	}
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644)
	if err != nil {
		return err
	}
	_, err = io.Copy(out, in)
	if cerr := out.Close(); err == nil {
		err = cerr
	}
	return err
}

func copyTree(src, dst string) error {
	return filepath.WalkDir(src, func(p string, d os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(src, p)
		if err != nil {
			return err
		}
		target := filepath.Join(dst, rel)
		if d.IsDir() {
			return os.MkdirAll(target, 0o755)
		}
		return copyFile(p, target)
	})
}
