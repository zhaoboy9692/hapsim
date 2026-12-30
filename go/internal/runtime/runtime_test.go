package runtime

import (
	"bytes"
	"encoding/binary"
	"hash/adler32"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
	"time"

	"hapsim/internal/hap"
)

func buildFakePolyfillABC() []byte {
	var buf bytes.Buffer
	hdr := make([]byte, 60)
	copy(hdr[:8], pandaMagic)
	hdr[12], hdr[13], hdr[14], hdr[15] = 12, 0, 2, 0
	buf.Write(hdr)
	buf.Write(cfgSlotBegin)
	buf.Write(bytes.Repeat([]byte(" "), CfgSlotCapacity))
	buf.Write(cfgSlotEnd)
	out := buf.Bytes()
	binary.LittleEndian.PutUint32(out[16:20], uint32(len(out)))
	binary.LittleEndian.PutUint32(out[8:12], adler32.Checksum(out[12:]))
	return out
}

func TestPatchPolyfillABCAndSpeed(t *testing.T) {
	tmp := t.TempDir()
	src := filepath.Join(tmp, "prebuilt.abc")
	dst := filepath.Join(tmp, "patched.abc")
	if err := os.WriteFile(src, buildFakePolyfillABC(), 0o644); err != nil {
		t.Fatal(err)
	}

	cfg := map[string]any{
		"width":   390,
		"height":  844,
		"density": 480,
		"bundle": map[string]any{
			"bundleName":  "com.tencent.wechat",
			"displayName": "微信",
		},
	}
	t0 := time.Now()
	info, err := PatchPolyfillABC(src, dst, cfg)
	elapsed := time.Since(t0)
	if err != nil {
		t.Fatalf("PatchPolyfillABC failed: %v", err)
	}
	if !info.Adler32OK || !info.HasCfgSlot {
		t.Fatalf("unexpected info: %+v", info)
	}
	raw, _ := os.ReadFile(dst)
	if !bytes.Contains(raw, []byte(`"bundleName":"com.tencent.wechat"`)) {
		t.Fatalf("patched abc missing bundleName JSON")
	}
	if !bytes.Contains(raw, []byte(`\u5fae\u4fe1`)) {
		t.Fatalf("expected pure-ASCII unicode escape for 微信")
	}
	if elapsed > 100*time.Millisecond {
		t.Fatalf("PatchPolyfillABC too slow: %v", elapsed)
	}

	// Also benchmark patching real prebuilt polyfills/build/hapsim_polyfill.abc if present
	repoRoot := filepath.Join("..", "..", "..")
	realABC := filepath.Join(repoRoot, "polyfills", "build", "hapsim_polyfill.abc")
	if fileExists(realABC) {
		realDst := filepath.Join(tmp, "real_patched.abc")
		t1 := time.Now()
		rinfo, err := PatchPolyfillABC(realABC, realDst, cfg)
		dt := time.Since(t1)
		if err != nil {
			t.Fatalf("PatchPolyfillABC on real abc failed: %v", err)
		}
		if !rinfo.Adler32OK || rinfo.Size < 100000 {
			t.Fatalf("unexpected real abc info: %+v", rinfo)
		}
		t.Logf("Patched real hapsim_polyfill.abc (%d B) in %v", rinfo.Size, dt)
	}
}

func TestSandboxDualSymlinksAndLock(t *testing.T) {
	tmp := t.TempDir()
	fakeHap := filepath.Join(tmp, "entry-signed.hap")
	if err := os.WriteFile(fakeHap, []byte("PK\x03\x04dummy"), 0o644); err != nil {
		t.Fatal(err)
	}
	bundle := &hap.AppBundle{
		BundleName: "com.tencent.wechat",
		LoadOrder:  []string{"entry"},
		Modules: map[string]*hap.HapModuleInfo{
			"entry": {
				ModuleName: "entry",
				ModuleType: "entry",
				SourceKind: "hap",
				SourcePath: fakeHap,
			},
		},
	}
	sb, err := OpenSandbox("com.tencent.wechat", filepath.Join(tmp, "state"), "slotA", true, os.Getpid())
	if err != nil {
		t.Fatalf("OpenSandbox failed: %v", err)
	}
	defer sb.Cleanup()

	// Acquiring the same slot concurrently must fail due to flock
	if _, err := OpenSandbox("com.tencent.wechat", filepath.Join(tmp, "state"), "slotA", false, os.Getpid()); err == nil {
		t.Fatalf("expected flock conflict on locked slot")
	}

	// Concurrent auto-slot multi-container allocation for the SAME bundle must yield 3 isolated slots + TmpDirs!
	stateRoot := filepath.Join(tmp, "multi-state")
	sbs := make([]*AppSandbox, 3)
	seenSlots := map[string]bool{}
	seenTmps := map[string]bool{}
	for i := 0; i < 3; i++ {
		s, err := OpenSandbox("com.concurrent.app", stateRoot, "", false, os.Getpid())
		if err != nil {
			t.Fatalf("concurrent OpenSandbox #%d failed: %v", i, err)
		}
		defer s.Cleanup()
		sbs[i] = s
		if seenSlots[s.Slot] {
			t.Fatalf("duplicate auto slot allocated: %s", s.Slot)
		}
		if seenTmps[s.TmpDir] {
			t.Fatalf("duplicate TmpDir allocated: %s", s.TmpDir)
		}
		seenSlots[s.Slot] = true
		seenTmps[s.TmpDir] = true
		if err := s.PublishInstance(19000+i, "", map[string]string{"bundle": "com.concurrent.app"}); err != nil {
			t.Fatalf("PublishInstance #%d failed: %v", i, err)
		}
	}

	if err := sb.SetupBundleSymlinks(bundle); err != nil {
		t.Fatalf("SetupBundleSymlinks failed: %v", err)
	}
	for _, rel := range []string{
		filepath.Join("el1", "bundle", "entry.hap"),
		filepath.Join("el1", "bundle", "entry-signed.hap"),
		filepath.Join(".idea", "previewer", "el1", "bundle", "entry.hap"),
		filepath.Join(".idea", "previewer", "el1", "bundle", "entry-signed.hap"),
	} {
		dst := filepath.Join(sb.SlotDir, rel)
		target, err := os.Readlink(dst)
		if err != nil || target != fakeHap {
			t.Fatalf("symlink %s -> %q (err=%v), want %q", dst, target, err, fakeHap)
		}
	}
}

func TestInspectStatusZeroIDEPaths(t *testing.T) {
	repoRoot, _ := filepath.Abs(filepath.Join("..", "..", ".."))
	st := InspectStatus(repoRoot)
	if !st.OK {
		t.Fatalf("InspectStatus returned ok=false")
	}
	txt := FormatStatus(st)
	if !strings.Contains(txt, "hapsim v2 Go+Rust standalone runtime status") {
		t.Fatalf("unexpected formatted status: %s", txt)
	}
	// Ensure zero IDE paths appear anywhere in search_order
	bad := "DevEco" + "-Studio"
	for _, p := range st.SearchOrder {
		if strings.Contains(p, bad) {
			t.Fatalf("forbidden path in SearchOrder: %s", p)
		}
	}
}

func TestPerSlotPersistentDeviceIdentityAndFreshRegen(t *testing.T) {
	tmp := t.TempDir()
	stateDir := filepath.Join(tmp, "state")

	serialRe := regexp.MustCompile(`^[0-9A-Z]{16}$`)
	udidRe := regexp.MustCompile(`^[0-9A-F]{64}$`)
	uuidRe := regexp.MustCompile(`^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$`)

	checkID := func(d *DeviceIdentity) {
		t.Helper()
		if d == nil {
			t.Fatal("nil DeviceIdentity")
		}
		if !serialRe.MatchString(d.Serial) {
			t.Fatalf("invalid serial format: %q", d.Serial)
		}
		if !udidRe.MatchString(d.UDID) {
			t.Fatalf("invalid udid format: %q", d.UDID)
		}
		if !uuidRe.MatchString(d.ODID) || !uuidRe.MatchString(d.OAID) {
			t.Fatalf("invalid UUID format: ODID=%q OAID=%q", d.ODID, d.OAID)
		}
		if d.ODID == d.OAID {
			t.Fatalf("ODID and OAID should be distinct: %q", d.ODID)
		}
		for _, v := range []string{d.Serial, d.UDID, d.ODID, d.OAID} {
			if strings.Contains(strings.ToLower(v), "hapsim") {
				t.Fatalf("simulator fingerprint leaked into %q", v)
			}
		}
	}

	// 1. First open creates persistent device_identity.json
	sb1, err := OpenSandbox("com.ctrip.harmonynext", stateDir, "slot-persist", false, os.Getpid())
	if err != nil {
		t.Fatal(err)
	}
	id1 := *sb1.Device
	checkID(&id1)
	sb1.Cleanup()

	// 2. Re-opening same slot WITHOUT --fresh must preserve exact same identity (zero drift)
	sb2, err := OpenSandbox("com.ctrip.harmonynext", stateDir, "slot-persist", false, os.Getpid())
	if err != nil {
		t.Fatal(err)
	}
	id2 := *sb2.Device
	sb2.Cleanup()
	if id1 != id2 {
		t.Fatalf("same-slot restart drifted identity: %+v != %+v", id1, id2)
	}

	// 3. Re-opening same slot WITH --fresh must regenerate brand new identity
	sb3, err := OpenSandbox("com.ctrip.harmonynext", stateDir, "slot-persist", true, os.Getpid())
	if err != nil {
		t.Fatal(err)
	}
	id3 := *sb3.Device
	checkID(&id3)
	if id3.Serial == id1.Serial || id3.UDID == id1.UDID || id3.ODID == id1.ODID || id3.OAID == id1.OAID {
		t.Fatalf("--fresh failed to regenerate identity: old=%+v new=%+v", id1, id3)
	}

	// 4. Verify polyfill ABC injection carries all 4 dynamic device fields & valid Adler-32
	repoRoot, _ := filepath.Abs(filepath.Join("..", "..", ".."))
	if fileExists(filepath.Join(repoRoot, "polyfills", "build", "hapsim_polyfill.abc")) {
		outDir := filepath.Join(tmp, "poly-out")
		_, info, err := PrepareStandalonePolyfillDirWithDevice(repoRoot, outDir, "", 1080, 2340, 480, sb3.DeviceConfigMap())
		if err != nil {
			t.Fatalf("PrepareStandalonePolyfillDirWithDevice failed: %v", err)
		}
		if !info.Adler32OK {
			t.Fatalf("Adler-32 invalid after device injection")
		}
		abcBytes, _ := os.ReadFile(filepath.Join(outDir, "hapsim_polyfill.abc"))
		for _, needle := range []string{id3.Serial, id3.UDID, id3.ODID, id3.OAID} {
			if !bytes.Contains(abcBytes, []byte(needle)) {
				t.Fatalf("patched hapsim_polyfill.abc missing injected device field %q", needle)
			}
		}
	}
	sb3.Cleanup()
}

func TestSanitizeSlotOnLaunchAndStaleSymlinkPrune(t *testing.T) {
	tmp := t.TempDir()
	stateDir := filepath.Join(tmp, "work")

	sb, err := OpenSandbox("com.example.demo", stateDir, "default", false, os.Getpid())
	if err != nil {
		t.Fatal(err)
	}
	defer sb.Cleanup()

	// Seed crash-triggered SafeMode downgrade flag + valid user prefs + temp junk + stale symlink
	prefsDir := filepath.Join(sb.SlotDir, "el2", "preferences")
	_ = os.MkdirAll(prefsDir, 0o755)
	safePath := filepath.Join(prefsDir, "safemode_prefs.json")
	bootPath := filepath.Join(prefsDir, "bootstrap.json")
	_ = os.WriteFile(safePath, []byte(`{"launch_frame_success":false}`), 0o644)
	_ = os.WriteFile(bootPath, []byte(`{"isPrivacyAgreed":true}`), 0o644)

	junkTmp := filepath.Join(sb.SlotDir, "el2", "base", "temp", "stale.tmp")
	_ = os.WriteFile(junkTmp, []byte("junk"), 0o644)

	// Seed Kuaishou-style MMKV performance_SafeMode* alongside a legitimate user MMKV store
	mmkvDir := filepath.Join(sb.SlotDir, ".idea", "previewer", "el2", "base", "haps", "kwai", "files", "mmkv")
	_ = os.MkdirAll(mmkvDir, 0o755)
	smFile := filepath.Join(mmkvDir, "performance_SafeMode")
	smCrc := filepath.Join(mmkvDir, "performance_SafeMode.crc")
	keepMmkv := filepath.Join(mmkvDir, "user_session")
	_ = os.WriteFile(smFile, []byte("abnormalLaunchCount=3"), 0o644)
	_ = os.WriteFile(smCrc, []byte("crc"), 0o644)
	_ = os.WriteFile(keepMmkv, []byte("keep-me"), 0o644)

	staleLink := filepath.Join(sb.SlotDir, "el1", "bundle", "obsolete_old.hap")
	_ = os.Symlink("/nonexistent/obsolete_old.hap", staleLink)

	// Prepare a fake current hap file for SetupBundleSymlinks
	curHap := filepath.Join(tmp, "entry_main.hap")
	_ = os.WriteFile(curHap, []byte("PK\x03\x04"), 0o644)
	bundle := &hap.AppBundle{
		BundleName:  "com.example.demo",
		VersionName: "10.69.21",
		VersionCode: 106921,
		LoadOrder:   []string{"entry_main"},
		Modules: map[string]*hap.HapModuleInfo{
			"entry_main": {
				ModuleName: "entry_main",
				ModuleType: "entry",
				SourceKind: "hap",
				SourcePath: curHap,
			},
		},
	}

	if err := sb.SetupBundleSymlinks(bundle); err != nil {
		t.Fatalf("SetupBundleSymlinks failed: %v", err)
	}
	sb.SanitizeSlotOnLaunch(bundle)

	if fileExists(safePath) {
		t.Fatalf("expected crash-triggered safemode_prefs.json to be cleared")
	}
	if !fileExists(bootPath) {
		t.Fatalf("expected valid bootstrap.json to be preserved")
	}
	if fileExists(junkTmp) {
		t.Fatalf("expected el2/base/temp junk to be cleaned")
	}
	if fileExists(smFile) || fileExists(smCrc) {
		t.Fatalf("expected performance_SafeMode* MMKV crash counters to be cleaned")
	}
	if !fileExists(keepMmkv) {
		t.Fatalf("expected unrelated MMKV user_session to be preserved")
	}
	if _, err := os.Lstat(staleLink); err == nil {
		t.Fatalf("expected stale .hap symlink to be pruned")
	}
	if _, err := os.Lstat(filepath.Join(sb.SlotDir, "el1", "bundle", "entry_main.hap")); err != nil {
		t.Fatalf("expected valid bundle symlink to remain: %v", err)
	}
	if !fileExists(filepath.Join(sb.SlotDir, "slot_meta.json")) {
		t.Fatalf("expected slot_meta.json to be written")
	}
}
