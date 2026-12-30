package runtime

import (
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"syscall"

	"hapsim/internal/hap"
)

var sandboxTmpSeq atomic.Uint64

// DeviceIdentity holds per-slot persistent realistic HarmonyOS device identifiers
// (zero hardcoded simulator fingerprints; regenerated cleanly on --fresh).
type DeviceIdentity struct {
	Serial string `json:"serial"` // 16-char uppercase alphanumeric
	UDID   string `json:"udid"`   // 64-char uppercase hex
	ODID   string `json:"ODID"`   // RFC4122 v4 UUID
	OAID   string `json:"oaid"`   // RFC4122 v4 UUID
}

// AppSandbox manages HarmonyOS EL1/EL2 persistent storage, flock slot locking,
// per-slot device identity, instance discovery metadata, and dual-path el1/bundle symlinks.
type AppSandbox struct {
	BundleName     string
	StateDir       string
	Slot           string
	SlotDir        string
	TmpDir         string
	ScreenshotsDir string
	Device         *DeviceIdentity
	lockFile       *os.File
	pid            int
}

// OpenSandbox initializes or acquires a locked data slot for bundleName.
func OpenSandbox(bundleName, stateDir, slot string, fresh bool, ownerPID int) (*AppSandbox, error) {
	if stateDir == "" {
		stateDir = StateDir("")
	}
	if ownerPID <= 0 {
		ownerPID = os.Getpid()
	}
	pkgRoot := filepath.Join(stateDir, "data", sanitizeSlotComponent(bundleName))
	if err := os.MkdirAll(pkgRoot, 0o755); err != nil {
		return nil, err
	}

	var chosenSlot string
	var lockF *os.File
	var slotDir string

	if slot != "" {
		chosenSlot = sanitizeSlotComponent(slot)
		slotDir = filepath.Join(pkgRoot, chosenSlot)
		if fresh {
			_ = os.RemoveAll(slotDir)
		}
		if err := os.MkdirAll(slotDir, 0o755); err != nil {
			return nil, err
		}
		lf, err := acquireLock(filepath.Join(slotDir, ".lock"))
		if err != nil {
			return nil, fmt.Errorf("data slot %q for %s is in use by another instance", chosenSlot, bundleName)
		}
		lockF = lf
	} else {
		for idx := 0; idx < 32; idx++ {
			cand := "default"
			if idx > 0 {
				cand = fmt.Sprintf("slot-%d", idx)
			}
			sd := filepath.Join(pkgRoot, cand)
			if err := os.MkdirAll(sd, 0o755); err != nil {
				return nil, err
			}
			lf, err := acquireLock(filepath.Join(sd, ".lock"))
			if err == nil {
				chosenSlot = cand
				slotDir = sd
				lockF = lf
				if fresh {
					// Preserve .lock while clearing data subdirectories
					clearSlotContents(slotDir)
				}
				break
			}
		}
		if lockF == nil {
			return nil, fmt.Errorf("no free data slot available for %s", bundleName)
		}
	}

	// Create HarmonyOS EL1/EL2 virtual sandbox hierarchy + .idea/previewer/config.json
	subdirs := []string{
		filepath.Join("el1", "base", "files"),
		filepath.Join("el1", "base", "cache"),
		filepath.Join("el1", "base", "temp"),
		filepath.Join("el1", "base", "preferences"),
		filepath.Join("el1", "database"),
		filepath.Join("el1", "bundle"),
		filepath.Join("el2", "base", "files"),
		filepath.Join("el2", "base", "cache"),
		filepath.Join("el2", "base", "temp"),
		filepath.Join("el2", "base", "preferences"),
		filepath.Join("el2", "database"),
		filepath.Join(".idea", "previewer", "el1", "bundle"),
	}
	for _, sub := range subdirs {
		if err := os.MkdirAll(filepath.Join(slotDir, sub), 0o755); err != nil {
			_ = releaseLock(lockF)
			return nil, err
		}
	}
	cfgFile := filepath.Join(slotDir, ".idea", "previewer", "config.json")
	if !fileExists(cfgFile) {
		_ = os.WriteFile(cfgFile, []byte("{}"), 0o644)
	}

	seq := sandboxTmpSeq.Add(1)
	tmpName := fmt.Sprintf("%d", ownerPID)
	if seq > 1 {
		tmpName = fmt.Sprintf("%d-%d", ownerPID, seq)
	}
	tmpDir := filepath.Join(stateDir, "tmp", tmpName)
	shotsDir := filepath.Join(stateDir, "screenshots")
	_ = os.MkdirAll(tmpDir, 0o755)
	_ = os.MkdirAll(shotsDir, 0o755)

	devID, err := loadOrCreateDeviceIdentity(slotDir)
	if err != nil {
		_ = releaseLock(lockF)
		return nil, err
	}
	_ = os.Remove(filepath.Join(slotDir, "device_identity.json.tmp"))

	return &AppSandbox{
		BundleName:     bundleName,
		StateDir:       stateDir,
		Slot:           chosenSlot,
		SlotDir:        slotDir,
		TmpDir:         tmpDir,
		ScreenshotsDir: shotsDir,
		Device:         devID,
		lockFile:       lockF,
		pid:            ownerPID,
	}, nil
}

// SlotMeta tracks schema & app version for a persistent sandbox slot so upgrades stay clean.
type SlotMeta struct {
	SchemaVersion int    `json:"schemaVersion"`
	BundleName    string `json:"bundleName"`
	VersionCode   int64  `json:"versionCode"`
	VersionName   string `json:"versionName"`
}

const currentSlotSchemaVersion = 2

// SanitizeSlotOnLaunch removes stale transient crash/temp artifacts from a reused slot
// (such as temp/ scratch files and crash-triggered SafeMode downgrade flags) while
// preserving all valid user state, login cookies, preferences, and device_identity.json.
func (s *AppSandbox) SanitizeSlotOnLaunch(bundle *hap.AppBundle) {
	if s == nil || s.SlotDir == "" {
		return
	}
	// 1. Clean ephemeral temp/ directories that may contain half-written files after a crash.
	tempDirs := []string{
		filepath.Join(s.SlotDir, "el1", "base", "temp"),
		filepath.Join(s.SlotDir, "el2", "base", "temp"),
		filepath.Join(s.SlotDir, ".idea", "previewer", "el1", "base", "temp"),
		filepath.Join(s.SlotDir, ".idea", "previewer", "el2", "base", "temp"),
	}
	for _, td := range tempDirs {
		if entries, err := os.ReadDir(td); err == nil {
			for _, e := range entries {
				_ = os.RemoveAll(filepath.Join(td, e.Name()))
			}
		}
	}

	// 2. Clear crash-triggered SafeMode downgrade marker (e.g. app safemode_prefs.json
	//    left with {"launch_frame_success":false} after an abnormal exit), so reused default
	//    slots never get permanently trapped in a degraded white-screen SafeMode loop.
	safeModeCands := []string{
		filepath.Join(s.SlotDir, "el2", "preferences", "safemode_prefs.json"),
		filepath.Join(s.SlotDir, "el2", "base", "preferences", "safemode_prefs.json"),
		filepath.Join(s.SlotDir, ".idea", "previewer", "el2", "preferences", "safemode_prefs.json"),
		filepath.Join(s.SlotDir, ".idea", "previewer", "el2", "base", "preferences", "safemode_prefs.json"),
	}
	for _, p := range safeModeCands {
		raw, err := os.ReadFile(p)
		if err != nil {
			continue
		}
		var obj map[string]any
		if json.Unmarshal(raw, &obj) == nil {
			if okVal, exists := obj["launch_frame_success"]; exists {
				if b, isBool := okVal.(bool); isBool && !b {
					_ = os.Remove(p)
				}
			}
		}
	}

	// 2b. Clear crash-triggered MMKV SafeMode counters (e.g. Kuaishou performance_SafeMode /
	//     performance_SafeMode.crc storing abnormalLaunchCount >= threshold that causes the
	//     app to skip PluginManager.initContainer/loadContent and render a black screen).
	//     Strictly scoped to files prefixed "performance_SafeMode" so all login/session MMKV
	//     stores (e.g. WeChat default slot) remain 100% untouched.
	mmkvDirs := []string{
		filepath.Join(s.SlotDir, "el2", "base", "files", "mmkv"),
		filepath.Join(s.SlotDir, ".idea", "previewer", "el2", "base", "files", "mmkv"),
	}
	for _, hapsRoot := range []string{
		filepath.Join(s.SlotDir, "el2", "base", "haps"),
		filepath.Join(s.SlotDir, ".idea", "previewer", "el2", "base", "haps"),
	} {
		if mods, err := os.ReadDir(hapsRoot); err == nil {
			for _, m := range mods {
				if m.IsDir() {
					mmkvDirs = append(mmkvDirs, filepath.Join(hapsRoot, m.Name(), "files", "mmkv"))
				}
			}
		}
	}
	for _, md := range mmkvDirs {
		if entries, err := os.ReadDir(md); err == nil {
			for _, e := range entries {
				if !e.IsDir() && strings.HasPrefix(e.Name(), "performance_SafeMode") {
					_ = os.Remove(filepath.Join(md, e.Name()))
				}
			}
		}
	}

	// 3. Persist/update slot_meta.json atomically.
	meta := SlotMeta{
		SchemaVersion: currentSlotSchemaVersion,
		BundleName:    s.BundleName,
	}
	if bundle != nil {
		meta.VersionCode = int64(bundle.VersionCode)
		meta.VersionName = bundle.VersionName
	}
	if data, err := json.MarshalIndent(meta, "", "  "); err == nil {
		mp := filepath.Join(s.SlotDir, "slot_meta.json")
		tmp := mp + ".tmp"
		if os.WriteFile(tmp, append(data, '\n'), 0o644) == nil {
			if os.Rename(tmp, mp) != nil {
				_ = os.Remove(tmp)
			}
		}
	}
}

// DeviceConfigMap returns the device identity map for polyfill 32KB config slot injection.
func (s *AppSandbox) DeviceConfigMap() map[string]any {
	if s == nil || s.Device == nil {
		return nil
	}
	return map[string]any{
		"serial": s.Device.Serial,
		"udid":   s.Device.UDID,
		"ODID":   s.Device.ODID,
		"oaid":   s.Device.OAID,
	}
}

func isValidDeviceIdentity(d *DeviceIdentity) bool {
	if d == nil {
		return false
	}
	if len(d.Serial) != 16 || len(d.UDID) != 64 || len(d.ODID) != 36 || len(d.OAID) != 36 {
		return false
	}
	for _, s := range []string{d.Serial, d.UDID, d.ODID, d.OAID} {
		if strings.Contains(strings.ToLower(s), "hapsim") {
			return false
		}
	}
	return true
}

func generateDeviceIdentity() (*DeviceIdentity, error) {
	const serialAlpha = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ"
	var rawSerial [16]byte
	if _, err := rand.Read(rawSerial[:]); err != nil {
		return nil, err
	}
	var sb strings.Builder
	sb.Grow(16)
	for i, b := range rawSerial {
		if i == 0 {
			// Avoid leading '0' to match typical hardware serials
			sb.WriteByte(serialAlpha[1+int(b)%(len(serialAlpha)-1)])
		} else {
			sb.WriteByte(serialAlpha[int(b)%len(serialAlpha)])
		}
	}

	var udidBytes [32]byte
	if _, err := rand.Read(udidBytes[:]); err != nil {
		return nil, err
	}
	udid := strings.ToUpper(hex.EncodeToString(udidBytes[:]))

	odid, err := newUUIDv4()
	if err != nil {
		return nil, err
	}
	oaid, err := newUUIDv4()
	if err != nil {
		return nil, err
	}
	return &DeviceIdentity{
		Serial: sb.String(),
		UDID:   udid,
		ODID:   odid,
		OAID:   oaid,
	}, nil
}

func newUUIDv4() (string, error) {
	var b [16]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	b[6] = (b[6] & 0x0f) | 0x40 // version 4
	b[8] = (b[8] & 0x3f) | 0x80 // RFC4122 variant
	return fmt.Sprintf("%08x-%04x-%04x-%04x-%012x",
		b[0:4], b[4:6], b[6:8], b[8:10], b[10:16]), nil
}

func loadOrCreateDeviceIdentity(slotDir string) (*DeviceIdentity, error) {
	idPath := filepath.Join(slotDir, "device_identity.json")
	if raw, err := os.ReadFile(idPath); err == nil {
		var existing DeviceIdentity
		if json.Unmarshal(raw, &existing) == nil && isValidDeviceIdentity(&existing) {
			return &existing, nil
		}
	}
	fresh, err := generateDeviceIdentity()
	if err != nil {
		return nil, err
	}
	data, err := json.MarshalIndent(fresh, "", "  ")
	if err != nil {
		return nil, err
	}
	tmpPath := idPath + ".tmp"
	if err := os.WriteFile(tmpPath, append(data, '\n'), 0o644); err != nil {
		return nil, err
	}
	if err := os.Rename(tmpPath, idPath); err != nil {
		_ = os.Remove(tmpPath)
		return nil, err
	}
	return fresh, nil
}

// SetupBundleSymlinks symlinks original .hap/.hsp files into BOTH <slot>/el1/bundle/
// AND <slot>/.idea/previewer/el1/bundle/ under both <module>.{hap,hsp} and original filename
// so realpath("/data/storage/el1/bundle/entry.hap") hits the real ZIP (e.g. WeChat libxwebcore ICU).
func (s *AppSandbox) SetupBundleSymlinks(bundle *hap.AppBundle) error {
	if s == nil || bundle == nil {
		return nil
	}
	bundleDirs := []string{
		filepath.Join(s.SlotDir, "el1", "bundle"),
		filepath.Join(s.SlotDir, ".idea", "previewer", "el1", "bundle"),
	}
	for _, bdir := range bundleDirs {
		if err := os.MkdirAll(bdir, 0o755); err != nil {
			return err
		}
		validNames := map[string]struct{}{}
		for _, mname := range bundle.LoadOrder {
			m := bundle.Modules[mname]
			if m == nil || (m.SourceKind != "hap" && m.SourceKind != "hsp") {
				continue
			}
			srcPkg, err := filepath.Abs(m.SourcePath)
			if err != nil || !fileExists(srcPkg) {
				continue
			}
			ext := strings.ToLower(filepath.Ext(srcPkg))
			if ext == "" {
				if m.ModuleType == "shared" {
					ext = ".hsp"
				} else {
					ext = ".hap"
				}
			}
			names := map[string]struct{}{
				mname + ext:           {},
				filepath.Base(srcPkg): {},
			}
			for lname := range names {
				validNames[lname] = struct{}{}
				dst := filepath.Join(bdir, lname)
				if cur, rerr := os.Readlink(dst); rerr == nil && cur == srcPkg {
					continue
				}
				_ = os.Remove(dst)
				_ = os.Symlink(srcPkg, dst)
			}
		}
		// Prune stale or dangling .hap/.hsp symlinks left over from older paths/versions.
		if entries, rerr := os.ReadDir(bdir); rerr == nil {
			for _, e := range entries {
				name := e.Name()
				if _, keep := validNames[name]; keep {
					continue
				}
				low := strings.ToLower(name)
				if !strings.HasSuffix(low, ".hap") && !strings.HasSuffix(low, ".hsp") {
					continue
				}
				p := filepath.Join(bdir, name)
				if fi, lerr := os.Lstat(p); lerr == nil && fi.Mode()&os.ModeSymlink != 0 {
					_ = os.Remove(p)
				}
			}
		}
	}
	return nil
}

// PublishInstance writes work/tmp/<pid>/{control.port,control.sock,launch.info} so `hapsim ctl list` discovers it.
func (s *AppSandbox) PublishInstance(controlPort int, controlUnix string, meta map[string]string) error {
	if s == nil {
		return nil
	}
	if err := os.MkdirAll(s.TmpDir, 0o755); err != nil {
		return err
	}
	if controlPort > 0 {
		if err := os.WriteFile(filepath.Join(s.TmpDir, "control.port"), []byte(fmt.Sprintf("%d\n", controlPort)), 0o644); err != nil {
			return err
		}
	}
	if controlUnix != "" {
		if err := os.WriteFile(filepath.Join(s.TmpDir, "control.sock"), []byte(controlUnix+"\n"), 0o644); err != nil {
			return err
		}
	}
	var sb strings.Builder
	for k, v := range meta {
		fmt.Fprintf(&sb, "%s=%s\n", k, v)
	}
	return os.WriteFile(filepath.Join(s.TmpDir, "launch.info"), []byte(sb.String()), 0o644)
}

// Cleanup releases the flock and removes work/tmp/<pid>.
func (s *AppSandbox) Cleanup() {
	if s == nil {
		return
	}
	if s.lockFile != nil {
		_ = releaseLock(s.lockFile)
		s.lockFile = nil
	}
	if s.TmpDir != "" {
		_ = os.RemoveAll(s.TmpDir)
	}
}

func sanitizeSlotComponent(s string) string {
	s = strings.TrimSpace(s)
	if s == "" {
		return "default"
	}
	var sb strings.Builder
	for _, r := range s {
		if (r >= 'a' && r <= 'z') || (r >= 'A' && r <= 'Z') || (r >= '0' && r <= '9') || r == '.' || r == '_' || r == '-' {
			sb.WriteRune(r)
		} else {
			sb.WriteByte('_')
		}
	}
	return sb.String()
}

func acquireLock(path string) (*os.File, error) {
	f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0o644)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		_ = f.Close()
		return nil, err
	}
	return f, nil
}

func releaseLock(f *os.File) error {
	if f == nil {
		return nil
	}
	_ = syscall.Flock(int(f.Fd()), syscall.LOCK_UN)
	return f.Close()
}

func clearSlotContents(slotDir string) {
	entries, err := os.ReadDir(slotDir)
	if err != nil {
		return
	}
	for _, e := range entries {
		if e.Name() == ".lock" {
			continue
		}
		_ = os.RemoveAll(filepath.Join(slotDir, e.Name()))
	}
}
