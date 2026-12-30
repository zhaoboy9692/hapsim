package hap

import (
	"archive/zip"
	"bytes"
	"encoding/binary"
	"encoding/json"
	"hash/adler32"
	"os"
	"path/filepath"
	"testing"
)

func buildSyntheticRestoolV2(entries []struct {
	id    uint32
	rtype uint32
	name  string
	val   string
}) []byte {
	var buf bytes.Buffer
	// 128-byte version header
	ver := make([]byte, 128)
	copy(ver, []byte("RestoolV2 1.0.0"))
	buf.Write(ver)
	// 128..140: file_size (placeholder), key_count=1, extra=0
	_ = binary.Write(&buf, binary.LittleEndian, uint32(0))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(1))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(0))

	// KEYS[0]: kid=0, param_count=0
	buf.WriteString("KEYS")
	_ = binary.Write(&buf, binary.LittleEndian, uint32(0))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(0))

	// Build data section after IDSS so offsets are exact
	// Compute IDSS size: 16 (IDSS hdr) + 12 (group hdr) + sum(12 + len(name))
	groupSize := 12
	for _, e := range entries {
		groupSize += 12 + len(e.name)
	}
	idssSize := 16 + groupSize
	dataBase := buf.Len() + idssSize

	var dataSec bytes.Buffer
	dataOffs := make([]uint32, len(entries))
	for i, e := range entries {
		dataOffs[i] = uint32(dataBase + dataSec.Len())
		// (drid, rsize, vcnt=1) + (kid=0, soff) + u16 len + val
		soff := uint32(dataBase + dataSec.Len() + 12 + 8)
		_ = binary.Write(&dataSec, binary.LittleEndian, e.id)
		_ = binary.Write(&dataSec, binary.LittleEndian, uint32(20+2+len(e.val)))
		_ = binary.Write(&dataSec, binary.LittleEndian, uint32(1))
		_ = binary.Write(&dataSec, binary.LittleEndian, uint32(0))
		_ = binary.Write(&dataSec, binary.LittleEndian, soff)
		_ = binary.Write(&dataSec, binary.LittleEndian, uint16(len(e.val)))
		dataSec.WriteString(e.val)
	}

	// Write IDSS
	buf.WriteString("IDSS")
	_ = binary.Write(&buf, binary.LittleEndian, uint32(idssSize))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(1))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(len(entries)))
	// Single group
	_ = binary.Write(&buf, binary.LittleEndian, uint32(9))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(groupSize))
	_ = binary.Write(&buf, binary.LittleEndian, uint32(len(entries)))
	for i, e := range entries {
		_ = binary.Write(&buf, binary.LittleEndian, e.id)
		_ = binary.Write(&buf, binary.LittleEndian, dataOffs[i])
		_ = binary.Write(&buf, binary.LittleEndian, uint32(len(e.name)))
		buf.WriteString(e.name)
	}
	buf.Write(dataSec.Bytes())
	out := buf.Bytes()
	binary.LittleEndian.PutUint32(out[128:132], uint32(len(out)))
	return out
}

func buildSyntheticPandaABC(corrupt bool) []byte {
	// 64 bytes: 60B header + 1 class offset (60 -> Wait, 60 < fsize=68)
	buf := make([]byte, 68)
	copy(buf[:8], PandaMagic)
	buf[12], buf[13], buf[14], buf[15] = 12, 0, 2, 0
	binary.LittleEndian.PutUint32(buf[16:20], uint32(len(buf))) // file_size
	binary.LittleEndian.PutUint32(buf[28:32], 1)                // num_classes = 1
	binary.LittleEndian.PutUint32(buf[32:36], 60)               // class_idx_off = 60
	binary.LittleEndian.PutUint32(buf[60:64], 64)               // valid offset in [60, 68)
	sum := adler32.Checksum(buf[12:])
	if corrupt {
		sum ^= 0xDEADBEEF
		binary.LittleEndian.PutUint32(buf[60:64], 0x99999999)
	}
	binary.LittleEndian.PutUint32(buf[8:12], sum)
	return buf
}

func writeZip(t *testing.T, p string, files map[string][]byte) {
	t.Helper()
	f, err := os.Create(p)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	zw := zip.NewWriter(f)
	for name, data := range files {
		w, err := zw.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := w.Write(data); err != nil {
			t.Fatal(err)
		}
	}
	if err := zw.Close(); err != nil {
		t.Fatal(err)
	}
}

func TestRestoolV2AndCodeProtectAndMultiHSP(t *testing.T) {
	tmp := t.TempDir()

	resIdx := buildSyntheticRestoolV2([]struct {
		id    uint32
		rtype uint32
		name  string
		val   string
	}{
		{0x01000001, 9, "app_name", "测试鸿蒙应用"},
	})
	idx := ParseResourceIndex(resIdx)
	if idx.Version != "RestoolV2 1.0.0" {
		t.Fatalf("unexpected Restool version: %q", idx.Version)
	}
	if got := idx.ResolveRef("$string:app_name", 0x01000001, false); got != "测试鸿蒙应用" {
		t.Fatalf("ResolveRef got %q, want 测试鸿蒙应用", got)
	}

	// Build a multi-HSP directory with dependency order shared -> entry + pkgContextInfo merge
	hspDir := filepath.Join(tmp, "bundle")
	if err := os.MkdirAll(hspDir, 0o755); err != nil {
		t.Fatal(err)
	}
	hspMJ := `{"app":{"bundleName":"com.test.demo","versionName":"2.0.0","versionCode":200},"module":{"name":"core_hsp","type":"shared","compileMode":"esmodule"}}`
	hspPkg := `{"@demo/core":{"packageName":"@demo/core","bundleName":"com.test.demo","version":"2.0.0","isSO":false}}`
	writeZip(t, filepath.Join(hspDir, "core_hsp.hsp"), map[string][]byte{
		"module.json":              []byte(hspMJ),
		"ets/modules.abc":          buildSyntheticPandaABC(false),
		"pkgContextInfo.json":      []byte(hspPkg),
		"libs/arm64-v8a/libfoo.so": []byte{0x7f, 'E', 'L', 'F'},
	})

	entryMJ := `{"app":{"bundleName":"com.test.demo","label":"$string:app_name","labelId":16777217,"versionName":"2.0.0","versionCode":200},"module":{"name":"entry","type":"entry","mainElement":"EntryAbility","compileMode":"esmodule","dependencies":[{"bundleName":"com.test.demo","moduleName":"core_hsp"}],"abilities":[{"name":"EntryAbility","srcEntry":"./ets/entryability/EntryAbility.ets"}]}}`
	entryPkg := `{"entry":{"packageName":"entry","bundleName":"com.test.demo","moduleName":"entry","version":"2.0.0","isSO":false}}`
	writeZip(t, filepath.Join(hspDir, "entry.hap"), map[string][]byte{
		"module.json":         []byte(entryMJ),
		"resources.index":     resIdx,
		"ets/modules.abc":     buildSyntheticPandaABC(false),
		"pkgContextInfo.json": []byte(entryPkg),
	})

	bundle, err := ParseBundle(hspDir, DefaultParseOptions())
	if err != nil {
		t.Fatalf("ParseBundle failed: %v", err)
	}
	if bundle.AppLabel != "测试鸿蒙应用" {
		t.Fatalf("AppLabel=%q, want 测试鸿蒙应用", bundle.AppLabel)
	}
	if !bundle.AllPlaintext {
		t.Fatalf("expected AllPlaintext=true, got summary=%v", bundle.EncryptionSummary)
	}
	if len(bundle.LoadOrder) != 2 || bundle.LoadOrder[0] != "core_hsp" || bundle.LoadOrder[1] != "entry" {
		t.Fatalf("unexpected load order: %v", bundle.LoadOrder)
	}

	// Extract & test MergeWorkspaceMetadata merges HSP pkgContextInfo into entry
	unpacked, err := ExtractBundle(bundle, filepath.Join(tmp, "unpacked"), true)
	if err != nil {
		t.Fatalf("ExtractBundle failed: %v", err)
	}
	modDirs := map[string]string{
		"core_hsp": filepath.Join(unpacked, "core_hsp"),
		"entry":    filepath.Join(unpacked, "entry"),
	}
	loaderPath, err := MergeWorkspaceMetadata(bundle, unpacked, modDirs)
	if err != nil {
		t.Fatalf("MergeWorkspaceMetadata failed: %v", err)
	}
	if _, err := os.Stat(loaderPath); err != nil {
		t.Fatalf("loader.json missing: %v", err)
	}
	rawPkg, err := os.ReadFile(filepath.Join(unpacked, "entry", "pkgContextInfo.json"))
	if err != nil {
		t.Fatalf("read merged pkgContextInfo.json: %v", err)
	}
	var merged map[string]any
	if err := json.Unmarshal(rawPkg, &merged); err != nil {
		t.Fatal(err)
	}
	if _, ok := merged["@demo/core"]; !ok {
		t.Fatalf("expected merged @demo/core in pkgContextInfo.json, got %v", merged)
	}

	// Test encrypted CodeProtect detection
	encPath := filepath.Join(tmp, "encrypted.hap")
	writeZip(t, encPath, map[string][]byte{
		"module.json":     []byte(entryMJ),
		"ets/modules.abc": buildSyntheticPandaABC(true),
	})
	encBundle, err := ParseBundle(encPath, DefaultParseOptions())
	if err != nil {
		t.Fatalf("ParseBundle encrypted failed: %v", err)
	}
	if encBundle.AllPlaintext {
		t.Fatalf("expected AllPlaintext=false for encrypted abc")
	}
	if got := encBundle.EncryptionSummary["entry"]; got != "encrypted_codeprotect" {
		t.Fatalf("expected encrypted_codeprotect, got %q", got)
	}
}

func TestRealCommercialRestoolV2AppsIfPresent(t *testing.T) {
	appsDir := filepath.Join("..", "..", "..", "work", "apps")
	if _, err := os.Stat(appsDir); err != nil {
		t.Skip("work/apps not present on this machine")
	}
	wantLabels := map[string]string{
		"com.tencent.wechat":    "微信",
		"com.ss.hm.ugc.aweme":   "抖音",
		"com.ctrip.harmonynext": "携程旅行",
	}
	for pkg, want := range wantLabels {
		p := filepath.Join(appsDir, pkg)
		if _, err := os.Stat(p); err != nil {
			continue
		}
		b, err := ParseBundle(p, ParseOptions{VerifyChecksum: false})
		if err != nil {
			t.Fatalf("ParseBundle(%s) failed: %v", pkg, err)
		}
		if b.AppLabel != want {
			t.Fatalf("%s AppLabel=%q, want %q (restool=%s)", pkg, b.AppLabel, want, b.GetEntry().RestoolVersion)
		}
	}
}
