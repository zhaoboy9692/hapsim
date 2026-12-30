package hap

import (
	"archive/zip"
	"bytes"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"hash/adler32"
	"io"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"syscall"
)

var (
	PandaMagic = []byte("PANDA\x00\x00\x00")
	HCIFMagic  = []byte("HCIF")
)

type NativeLibInfo struct {
	Path           string `json:"path"`
	Name           string `json:"name"`
	ABI            string `json:"abi"`
	Size           int64  `json:"size"`
	CompressedSize int64  `json:"compressed_size"`
}

type EncryptionInfo struct {
	Status              string `json:"status"` // plaintext | decrypted | encrypted_codeprotect | encrypted_unknown | no_abc
	HasABC              bool   `json:"has_abc"`
	ABCSize             int64  `json:"abc_size"`
	ABCVersion          string `json:"abc_version"`
	ABCNumClasses       uint32 `json:"abc_num_classes"`
	HasEncryptMetadata  bool   `json:"has_encrypt_metadata"`
	EncryptRegionOffset uint32 `json:"encrypt_region_offset"`
	EncryptRegionLength uint32 `json:"encrypt_region_length"`
	ClassTableValid     bool   `json:"class_table_valid"`
	ChecksumVerified    *bool  `json:"checksum_verified"`
	Detail              string `json:"detail"`
}

type AbilityInfo struct {
	Name        string           `json:"name"`
	SrcEntry    string           `json:"src_entry"`
	LabelRef    string           `json:"label_ref"`
	Label       string           `json:"label"`
	IconRef     string           `json:"icon_ref"`
	IconPath    string           `json:"icon_path"`
	Exported    bool             `json:"exported"`
	LaunchType  string           `json:"launch_type"`
	Orientation string           `json:"orientation"`
	IsMain      bool             `json:"is_main"`
	Skills      []map[string]any `json:"skills"`
}

type DependencyRef struct {
	BundleName  string `json:"bundle_name"`
	ModuleName  string `json:"module_name"`
	VersionCode int    `json:"version_code"`
}

type HapModuleInfo struct {
	SourcePath         string          `json:"source_path"`
	SourceKind         string          `json:"source_kind"` // hap | hsp | app_member | unpacked_dir
	BundleName         string          `json:"bundle_name"`
	AppLabelRef        string          `json:"app_label_ref"`
	AppLabel           string          `json:"app_label"`
	AppIconRef         string          `json:"app_icon_ref"`
	AppIconPath        string          `json:"app_icon_path"`
	VersionName        string          `json:"version_name"`
	VersionCode        int             `json:"version_code"`
	Vendor             string          `json:"vendor"`
	MinAPIVersion      int             `json:"min_api_version"`
	TargetAPIVersion   int             `json:"target_api_version"`
	CompileSDKVersion  string          `json:"compile_sdk_version"`
	ModuleName         string          `json:"module_name"`
	ModuleType         string          `json:"module_type"` // entry | feature | shared
	PackageName        string          `json:"package_name"`
	MainElement        string          `json:"main_element"`
	SrcEntry           string          `json:"src_entry"`
	PagesRef           string          `json:"pages_ref"`
	Pages              []string        `json:"pages"`
	DeviceTypes        []string        `json:"device_types"`
	VirtualMachine     string          `json:"virtual_machine"`
	CompileMode        string          `json:"compile_mode"`
	RouterMapRef       string          `json:"router_map_ref,omitempty"`
	AppStartupRef      string          `json:"app_startup_ref,omitempty"`
	Abilities          []AbilityInfo   `json:"abilities"`
	Dependencies       []DependencyRef `json:"dependencies"`
	Permissions        []string        `json:"permissions"`
	NativeLibs         []NativeLibInfo `json:"native_libs"`
	NativeLibDirs      []string        `json:"native_lib_dirs"`
	Encryption         EncryptionInfo  `json:"encryption"`
	ResourceCount      int             `json:"resource_count"`
	RestoolVersion     string          `json:"restool_version"`
	FrameworksDetected []string        `json:"frameworks_detected"`
	FileSize           int64           `json:"file_size"`
	IconBytesHint      string          `json:"icon_bytes_hint"`
	MemberInApp        string          `json:"member_in_app"`
}

type AppBundle struct {
	InputPath           string                    `json:"input_path"`
	BundleName          string                    `json:"bundle_name"`
	AppLabel            string                    `json:"app_label"`
	VersionName         string                    `json:"version_name"`
	VersionCode         int                       `json:"version_code"`
	EntryModule         string                    `json:"entry_module"`
	MainAbility         string                    `json:"main_ability"`
	Modules             map[string]*HapModuleInfo `json:"modules"`
	LoadOrder           []string                  `json:"load_order"`
	MissingDependencies []map[string]string       `json:"missing_dependencies"`
	SkippedDuplicates   []map[string]string       `json:"skipped_duplicates"`
	TotalSoCount        int                       `json:"total_so_count"`
	AllPlaintext        bool                      `json:"all_plaintext"`
	EncryptionSummary   map[string]string         `json:"encryption_summary"`
	FrameworksDetected  []string                  `json:"frameworks_detected"`
}

func (b *AppBundle) GetEntry() *HapModuleInfo {
	if b == nil {
		return nil
	}
	if b.EntryModule != "" {
		if m, ok := b.Modules[b.EntryModule]; ok {
			return m
		}
	}
	for _, m := range b.Modules {
		if m.ModuleType == "entry" {
			return m
		}
	}
	for _, name := range b.LoadOrder {
		if m, ok := b.Modules[name]; ok {
			return m
		}
	}
	return nil
}

// ParseOptions configures bundle inspection.
type ParseOptions struct {
	VerifyChecksum bool
}

// DefaultParseOptions enables full PANDA Adler-32 checksum verification.
func DefaultParseOptions() ParseOptions {
	return ParseOptions{VerifyChecksum: true}
}

// ParseBundle parses a .hap/.hsp, .app archive, directory of .hap/.hsp packages, or unpacked module dir.
func ParseBundle(target string, opts ParseOptions) (*AppBundle, error) {
	abs, err := filepath.Abs(expandUser(target))
	if err != nil {
		return nil, err
	}
	st, err := os.Stat(abs)
	if err != nil {
		return nil, fmt.Errorf("target not found: %s: %w", abs, err)
	}

	var rawModules []*HapModuleInfo
	if st.IsDir() {
		if fileExists(filepath.Join(abs, "module.json")) {
			m, err := parseUnpackedModuleDir(abs, opts.VerifyChecksum)
			if err != nil {
				return nil, err
			}
			rawModules = append(rawModules, m)
		} else {
			entries, err := os.ReadDir(abs)
			if err != nil {
				return nil, err
			}
			var files []string
			for _, e := range entries {
				if e.IsDir() {
					continue
				}
				ext := strings.ToLower(filepath.Ext(e.Name()))
				if ext == ".hap" || ext == ".hsp" || ext == ".app" {
					files = append(files, filepath.Join(abs, e.Name()))
				}
			}
			sort.Strings(files)
			if len(files) == 0 {
				var subdirs []string
				for _, e := range entries {
					if e.IsDir() && fileExists(filepath.Join(abs, e.Name(), "module.json")) {
						subdirs = append(subdirs, filepath.Join(abs, e.Name()))
					}
				}
				sort.Strings(subdirs)
				for _, sd := range subdirs {
					m, err := parseUnpackedModuleDir(sd, opts.VerifyChecksum)
					if err != nil {
						return nil, err
					}
					rawModules = append(rawModules, m)
				}
			}
			for _, f := range files {
				ext := strings.ToLower(filepath.Ext(f))
				if ext == ".app" {
					ms, err := parseAppArchive(f, opts.VerifyChecksum)
					if err != nil {
						return nil, err
					}
					rawModules = append(rawModules, ms...)
				} else {
					kind := "hap"
					if ext == ".hsp" {
						kind = "hsp"
					}
					m, err := parseZipModuleFile(f, kind, opts.VerifyChecksum)
					if err != nil {
						return nil, err
					}
					rawModules = append(rawModules, m)
				}
			}
		}
	} else {
		ext := strings.ToLower(filepath.Ext(abs))
		if ext == ".app" {
			ms, err := parseAppArchive(abs, opts.VerifyChecksum)
			if err != nil {
				return nil, err
			}
			rawModules = append(rawModules, ms...)
		} else {
			zr, err := zip.OpenReader(abs)
			if err != nil {
				return nil, fmt.Errorf("open archive %s: %w", abs, err)
			}
			hasModJSON := false
			hasNested := false
			for _, f := range zr.File {
				if f.Name == "module.json" {
					hasModJSON = true
				}
				ln := strings.ToLower(f.Name)
				if strings.HasSuffix(ln, ".hap") || strings.HasSuffix(ln, ".hsp") {
					hasNested = true
				}
			}
			if hasModJSON {
				kind := "hap"
				if ext == ".hsp" {
					kind = "hsp"
				}
				m, perr := parseZipModule(&zr.Reader, abs, kind, st.Size(), opts.VerifyChecksum, "")
				_ = zr.Close()
				if perr != nil {
					return nil, perr
				}
				rawModules = append(rawModules, m)
			} else {
				_ = zr.Close()
				if !hasNested {
					return nil, fmt.Errorf("archive contains neither module.json nor nested .hap/.hsp: %s", abs)
				}
				ms, err := parseAppArchive(abs, opts.VerifyChecksum)
				if err != nil {
					return nil, err
				}
				rawModules = append(rawModules, ms...)
			}
		}
	}

	if len(rawModules) == 0 {
		return nil, fmt.Errorf("no valid HAP/HSP modules found in: %s", abs)
	}

	modules := make(map[string]*HapModuleInfo, len(rawModules))
	var skipped []map[string]string
	for _, m := range rawModules {
		key := m.ModuleName
		if key == "" {
			key = strings.TrimSuffix(filepath.Base(m.SourcePath), filepath.Ext(m.SourcePath))
		}
		prev, exists := modules[key]
		if !exists {
			modules[key] = m
			continue
		}
		newR := encryptionRank(m.Encryption.Status)
		oldR := encryptionRank(prev.Encryption.Status)
		preferNew := newR > oldR || (newR == oldR && strings.Contains(strings.ToLower(filepath.Base(m.SourcePath)), "decrypted"))
		if preferNew {
			skipped = append(skipped, map[string]string{
				"module":        key,
				"skipped":       prev.SourcePath,
				"skippedStatus": prev.Encryption.Status,
				"kept":          m.SourcePath,
				"keptStatus":    m.Encryption.Status,
			})
			modules[key] = m
		} else {
			skipped = append(skipped, map[string]string{
				"module":        key,
				"skipped":       m.SourcePath,
				"skippedStatus": m.Encryption.Status,
				"kept":          prev.SourcePath,
				"keptStatus":    prev.Encryption.Status,
			})
		}
	}

	var entryMod *HapModuleInfo
	for _, m := range modules {
		if m.ModuleType == "entry" {
			entryMod = m
			break
		}
	}
	if entryMod == nil {
		for _, m := range modules {
			entryMod = m
			break
		}
	}

	bundleName := entryMod.BundleName
	appLabel := entryMod.AppLabel
	if appLabel == "" {
		appLabel = bundleName
	}
	loadOrder, missingDeps := topoSortModules(modules, bundleName)

	mainAbility := entryMod.MainElement
	if mainAbility == "" && len(entryMod.Abilities) > 0 {
		mainAbility = entryMod.Abilities[0].Name
	}
	encSummary := make(map[string]string, len(modules))
	allPlain := true
	totalSo := 0
	fwSet := make(map[string]struct{})
	for name, mod := range modules {
		encSummary[name] = mod.Encryption.Status
		if mod.Encryption.Status != "plaintext" && mod.Encryption.Status != "decrypted" && mod.Encryption.Status != "no_abc" {
			allPlain = false
		}
		totalSo += len(mod.NativeLibs)
		for _, fw := range mod.FrameworksDetected {
			fwSet[fw] = struct{}{}
		}
	}
	allFW := make([]string, 0, len(fwSet))
	for fw := range fwSet {
		allFW = append(allFW, fw)
	}
	sort.Strings(allFW)

	if missingDeps == nil {
		missingDeps = []map[string]string{}
	}
	if skipped == nil {
		skipped = []map[string]string{}
	}

	return &AppBundle{
		InputPath:           abs,
		BundleName:          bundleName,
		AppLabel:            appLabel,
		VersionName:         entryMod.VersionName,
		VersionCode:         entryMod.VersionCode,
		EntryModule:         entryMod.ModuleName,
		MainAbility:         mainAbility,
		Modules:             modules,
		LoadOrder:           loadOrder,
		MissingDependencies: missingDeps,
		SkippedDuplicates:   skipped,
		TotalSoCount:        totalSo,
		AllPlaintext:        allPlain,
		EncryptionSummary:   encSummary,
		FrameworksDetected:  allFW,
	}, nil
}

func parseAppArchive(appPath string, verifyChecksum bool) ([]*HapModuleInfo, error) {
	outer, err := zip.OpenReader(appPath)
	if err != nil {
		return nil, err
	}
	defer outer.Close()

	var members []*zip.File
	for _, f := range outer.File {
		ln := strings.ToLower(f.Name)
		if strings.HasSuffix(ln, ".hap") || strings.HasSuffix(ln, ".hsp") {
			members = append(members, f)
		}
	}
	sort.Slice(members, func(i, j int) bool { return members[i].Name < members[j].Name })

	var out []*HapModuleInfo
	for _, m := range members {
		raw, err := readZipFile(m)
		if err != nil {
			return nil, err
		}
		inner, err := zip.NewReader(bytes.NewReader(raw), int64(len(raw)))
		if err != nil {
			continue
		}
		hasMJ := false
		for _, f := range inner.File {
			if f.Name == "module.json" {
				hasMJ = true
				break
			}
		}
		if !hasMJ {
			continue
		}
		info, err := parseZipModule(inner, appPath, "app_member", int64(len(raw)), verifyChecksum, m.Name)
		if err != nil {
			return nil, err
		}
		out = append(out, info)
	}
	return out, nil
}

func parseZipModuleFile(p, kind string, verifyChecksum bool) (*HapModuleInfo, error) {
	st, err := os.Stat(p)
	if err != nil {
		return nil, err
	}
	zr, err := zip.OpenReader(p)
	if err != nil {
		return nil, err
	}
	defer zr.Close()
	return parseZipModule(&zr.Reader, p, kind, st.Size(), verifyChecksum, "")
}

func parseZipModule(zr *zip.Reader, sourcePath, sourceKind string, fileSize int64, verifyChecksum bool, memberInApp string) (*HapModuleInfo, error) {
	byName := make(map[string]*zip.File, len(zr.File))
	for _, f := range zr.File {
		byName[f.Name] = f
	}
	mjFile, ok := byName["module.json"]
	if !ok {
		return nil, fmt.Errorf("archive has no module.json: %s", sourcePath)
	}
	mjBytes, err := readZipFile(mjFile)
	if err != nil {
		return nil, err
	}
	readEntry := func(name string) ([]byte, error) {
		f, ok := byName[name]
		if !ok {
			return nil, os.ErrNotExist
		}
		return readZipFile(f)
	}
	namesSet := make(map[string]struct{}, len(byName))
	for k := range byName {
		namesSet[k] = struct{}{}
	}

	var nativeLibs []NativeLibInfo
	nativeDirs := make(map[string]struct{})
	for _, f := range zr.File {
		if strings.HasPrefix(f.Name, "libs/") && strings.HasSuffix(f.Name, ".so") {
			parts := strings.Split(f.Name, "/")
			abi := "unknown"
			if len(parts) >= 3 {
				abi = parts[1]
			}
			parent := path.Dir(f.Name)
			if parent != "." && parent != "" {
				nativeDirs[parent] = struct{}{}
			}
			nativeLibs = append(nativeLibs, NativeLibInfo{
				Path:           f.Name,
				Name:           parts[len(parts)-1],
				ABI:            abi,
				Size:           int64(f.UncompressedSize64),
				CompressedSize: int64(f.CompressedSize64),
			})
		}
	}

	var abcSize int64
	var abcBytes []byte
	var abcLoaded bool
	abcFile, hasABC := byName["ets/modules.abc"]
	if hasABC {
		abcSize = int64(abcFile.UncompressedSize64)
	}
	abcReader := func(offset, length int64) ([]byte, error) {
		if !hasABC {
			return nil, os.ErrNotExist
		}
		if !abcLoaded {
			var rerr error
			abcBytes, rerr = readZipFile(abcFile)
			if rerr != nil {
				return nil, rerr
			}
			abcLoaded = true
		}
		if offset >= int64(len(abcBytes)) {
			return nil, nil
		}
		end := offset + length
		if end > int64(len(abcBytes)) {
			end = int64(len(abcBytes))
		}
		return abcBytes[offset:end], nil
	}

	return buildModuleInfo(
		mjBytes, readEntry, namesSet, nativeLibs, nativeDirs,
		hasABC, abcSize, abcReader,
		sourcePath, sourceKind, fileSize, verifyChecksum, memberInApp,
	)
}

func parseUnpackedModuleDir(dirPath string, verifyChecksum bool) (*HapModuleInfo, error) {
	mjPath := filepath.Join(dirPath, "module.json")
	mjBytes, err := os.ReadFile(mjPath)
	if err != nil {
		return nil, fmt.Errorf("unpacked module dir lacks module.json: %s", dirPath)
	}
	allFiles := make(map[string]string)
	namesSet := make(map[string]struct{})
	var totalSize int64
	var nativeLibs []NativeLibInfo
	nativeDirs := make(map[string]struct{})

	_ = filepath.WalkDir(dirPath, func(p string, d os.DirEntry, werr error) error {
		if werr != nil || d.IsDir() {
			return nil
		}
		rel, rerr := filepath.Rel(dirPath, p)
		if rerr != nil {
			return nil
		}
		rel = filepath.ToSlash(rel)
		allFiles[rel] = p
		namesSet[rel] = struct{}{}
		var sz int64
		if fi, serr := d.Info(); serr == nil {
			sz = fi.Size()
			totalSize += sz
		}
		if strings.HasPrefix(rel, "libs/") && strings.HasSuffix(rel, ".so") {
			parts := strings.Split(rel, "/")
			abi := "unknown"
			if len(parts) >= 3 {
				abi = parts[1]
			}
			parent := path.Dir(rel)
			if parent != "." && parent != "" {
				nativeDirs[parent] = struct{}{}
			}
			nativeLibs = append(nativeLibs, NativeLibInfo{
				Path:           rel,
				Name:           parts[len(parts)-1],
				ABI:            abi,
				Size:           sz,
				CompressedSize: sz,
			})
		}
		return nil
	})

	readEntry := func(name string) ([]byte, error) {
		p, ok := allFiles[name]
		if !ok {
			return nil, os.ErrNotExist
		}
		return os.ReadFile(p)
	}

	abcPath, hasABC := allFiles["ets/modules.abc"]
	var abcSize int64
	if hasABC {
		if fi, serr := os.Stat(abcPath); serr == nil {
			abcSize = fi.Size()
		}
	}
	abcReader := func(offset, length int64) ([]byte, error) {
		if !hasABC {
			return nil, os.ErrNotExist
		}
		f, err := os.Open(abcPath)
		if err != nil {
			return nil, err
		}
		defer f.Close()
		if _, err := f.Seek(offset, io.SeekStart); err != nil {
			return nil, err
		}
		buf := make([]byte, length)
		n, err := io.ReadFull(f, buf)
		if err != nil && !errors.Is(err, io.ErrUnexpectedEOF) && !errors.Is(err, io.EOF) {
			return nil, err
		}
		return buf[:n], nil
	}

	return buildModuleInfo(
		mjBytes, readEntry, namesSet, nativeLibs, nativeDirs,
		hasABC, abcSize, abcReader,
		dirPath, "unpacked_dir", totalSize, verifyChecksum, "",
	)
}

func buildModuleInfo(
	mjBytes []byte,
	readEntry func(string) ([]byte, error),
	namesSet map[string]struct{},
	nativeLibs []NativeLibInfo,
	nativeDirs map[string]struct{},
	hasABC bool,
	abcSize int64,
	abcReader func(int64, int64) ([]byte, error),
	sourcePath, sourceKind string,
	fileSize int64,
	verifyChecksum bool,
	memberInApp string,
) (*HapModuleInfo, error) {
	var mj map[string]any
	if err := json.Unmarshal(mjBytes, &mj); err != nil {
		return nil, fmt.Errorf("parse module.json (%s): %w", sourcePath, err)
	}
	appMap := mapVal(mj, "app")
	modMap := mapVal(mj, "module")

	resIndex := newResourceIndex("", nil)
	if _, ok := namesSet["resources.index"]; ok {
		if raw, err := readEntry("resources.index"); err == nil {
			resIndex = ParseResourceIndex(raw)
		}
	}

	bundleName := strVal(appMap, "bundleName")
	moduleName := strVal(modMap, "name")
	moduleType := strVal(modMap, "type")
	if moduleType == "" {
		moduleType = "entry"
	}
	mainElement := strVal(modMap, "mainElement")

	appLabelRef := strVal(appMap, "label")
	appLabel := resIndex.ResolveRef(appLabelRef, uint32(intVal(appMap, "labelId")), false)
	if appLabel == "" {
		appLabel = bundleName
	}

	appIconRef := strVal(appMap, "icon")
	appIconPath, bestIcon := resolveIconAsset(readEntry, namesSet, resIndex, appIconRef, uint32(intVal(appMap, "iconId")), moduleName)

	pagesRef := strVal(modMap, "pages")
	var pages []string
	if pagesRef != "" {
		pVal := resIndex.ResolveRef(pagesRef, 0, false)
		pNorm := normalizeResourcePath(pVal, moduleName, namesSet)
		if _, exists := namesSet[pNorm]; !exists && strings.HasPrefix(pagesRef, "$profile:") {
			cand := "resources/base/profile/" + strings.TrimPrefix(pagesRef, "$profile:") + ".json"
			if _, ok := namesSet[cand]; ok {
				pNorm = cand
			}
		}
		if raw, err := readEntry(pNorm); err == nil {
			var pObj struct {
				Src []string `json:"src"`
			}
			if json.Unmarshal(raw, &pObj) == nil && len(pObj.Src) > 0 {
				pages = pObj.Src
			}
		}
	}

	var abilities []AbilityInfo
	if abSlice, ok := modMap["abilities"].([]any); ok {
		for _, item := range abSlice {
			ab, ok := item.(map[string]any)
			if !ok {
				continue
			}
			abName := strVal(ab, "name")
			abLabelRef := strVal(ab, "label")
			abLabel := resIndex.ResolveRef(abLabelRef, uint32(intVal(ab, "labelId")), false)
			if abLabel == "" {
				abLabel = abName
			}
			abIconRef := strVal(ab, "icon")
			abIconPath, abBest := resolveIconAsset(readEntry, namesSet, resIndex, abIconRef, uint32(intVal(ab, "iconId")), moduleName)
			if bestIcon == "" && abBest != "" {
				bestIcon = abBest
			}
			var skills []map[string]any
			isHome := false
			if skSlice, ok := ab["skills"].([]any); ok {
				for _, skItem := range skSlice {
					sk, ok := skItem.(map[string]any)
					if !ok {
						continue
					}
					skills = append(skills, sk)
					for _, a := range strSlice(sk["actions"]) {
						if a == "action.system.home" {
							isHome = true
						}
					}
					for _, e := range strSlice(sk["entities"]) {
						if e == "entity.system.home" {
							isHome = true
						}
					}
				}
			}
			launchType := strVal(ab, "launchType")
			if launchType == "" {
				launchType = "singleton"
			}
			orientation := strVal(ab, "orientation")
			if orientation == "" {
				orientation = "unspecified"
			}
			abilities = append(abilities, AbilityInfo{
				Name:        abName,
				SrcEntry:    strVal(ab, "srcEntry"),
				LabelRef:    abLabelRef,
				Label:       abLabel,
				IconRef:     abIconRef,
				IconPath:    abIconPath,
				Exported:    boolVal(ab, "exported"),
				LaunchType:  launchType,
				Orientation: orientation,
				IsMain:      abName == mainElement || isHome,
				Skills:      skills,
			})
		}
	}

	var deps []DependencyRef
	if depSlice, ok := modMap["dependencies"].([]any); ok {
		for _, item := range depSlice {
			dm, ok := item.(map[string]any)
			if !ok {
				continue
			}
			bn := strVal(dm, "bundleName")
			if bn == "" {
				bn = bundleName
			}
			deps = append(deps, DependencyRef{
				BundleName:  bn,
				ModuleName:  strVal(dm, "moduleName"),
				VersionCode: intVal(dm, "versionCode"),
			})
		}
	}

	var perms []string
	if rpSlice, ok := modMap["requestPermissions"].([]any); ok {
		for _, item := range rpSlice {
			switch v := item.(type) {
			case string:
				if v != "" {
					perms = append(perms, v)
				}
			case map[string]any:
				if n := strVal(v, "name"); n != "" {
					perms = append(perms, n)
				}
			}
		}
	}

	sort.Slice(nativeLibs, func(i, j int) bool {
		if nativeLibs[i].ABI != nativeLibs[j].ABI {
			return nativeLibs[i].ABI < nativeLibs[j].ABI
		}
		return nativeLibs[i].Path < nativeLibs[j].Path
	})
	libDirs := make([]string, 0, len(nativeDirs))
	for d := range nativeDirs {
		libDirs = append(libDirs, d)
	}
	sort.Strings(libDirs)

	_, hasMeta := namesSet["encrypt/metadata.info"]
	var encOff, encLen uint32
	if hasMeta {
		if raw, err := readEntry("encrypt/metadata.info"); err == nil && len(raw) >= 60 && bytes.Equal(raw[:4], HCIFMagic) {
			encOff = binary.LittleEndian.Uint32(raw[52:56])
			encLen = binary.LittleEndian.Uint32(raw[56:60])
		}
	}

	var encInfo EncryptionInfo
	if hasABC {
		encInfo = inspectABCEncryption(abcReader, abcSize, hasMeta, encOff, encLen, verifyChecksum)
	} else {
		encInfo = EncryptionInfo{
			Status:              "no_abc",
			HasABC:              false,
			HasEncryptMetadata:  hasMeta,
			EncryptRegionOffset: encOff,
			EncryptRegionLength: encLen,
			Detail:              "No ets/modules.abc in module",
		}
	}

	frameworks := detectFrameworks(nativeLibs, namesSet, modMap)

	return &HapModuleInfo{
		SourcePath:         sourcePath,
		SourceKind:         sourceKind,
		BundleName:         bundleName,
		AppLabelRef:        appLabelRef,
		AppLabel:           appLabel,
		AppIconRef:         appIconRef,
		AppIconPath:        appIconPath,
		VersionName:        strVal(appMap, "versionName"),
		VersionCode:        intVal(appMap, "versionCode"),
		Vendor:             strVal(appMap, "vendor"),
		MinAPIVersion:      intVal(appMap, "minAPIVersion"),
		TargetAPIVersion:   intVal(appMap, "targetAPIVersion"),
		CompileSDKVersion:  anyToString(appMap["compileSdkVersion"]),
		ModuleName:         moduleName,
		ModuleType:         moduleType,
		PackageName:        strVal(modMap, "packageName"),
		MainElement:        mainElement,
		SrcEntry:           strVal(modMap, "srcEntry"),
		PagesRef:           pagesRef,
		Pages:              pages,
		DeviceTypes:        strSlice(modMap["deviceTypes"]),
		VirtualMachine:     strVal(modMap, "virtualMachine"),
		CompileMode:        strVal(modMap, "compileMode"),
		RouterMapRef:       strVal(modMap, "routerMap"),
		AppStartupRef:      strVal(modMap, "appStartup"),
		Abilities:          abilities,
		Dependencies:       deps,
		Permissions:        perms,
		NativeLibs:         nativeLibs,
		NativeLibDirs:      libDirs,
		Encryption:         encInfo,
		ResourceCount:      len(resIndex.Entries),
		RestoolVersion:     resIndex.Version,
		FrameworksDetected: frameworks,
		FileSize:           fileSize,
		IconBytesHint:      bestIcon,
		MemberInApp:        memberInApp,
	}, nil
}

func inspectABCEncryption(
	abcReader func(int64, int64) ([]byte, error),
	abcSize int64,
	hasEncryptMeta bool,
	encOff, encLen uint32,
	verifyChecksum bool,
) EncryptionInfo {
	if abcSize <= 0 {
		return EncryptionInfo{Status: "no_abc", HasEncryptMetadata: hasEncryptMeta, Detail: "No ets/modules.abc found"}
	}
	header, err := abcReader(0, 60)
	if err != nil || len(header) < 60 {
		return EncryptionInfo{
			Status:             "encrypted_unknown",
			HasABC:             true,
			ABCSize:            abcSize,
			HasEncryptMetadata: hasEncryptMeta,
			Detail:             fmt.Sprintf("Truncated abc header (%d bytes)", len(header)),
		}
	}
	if !bytes.Equal(header[:8], PandaMagic) {
		return EncryptionInfo{
			Status:              "encrypted_unknown",
			HasABC:              true,
			ABCSize:             abcSize,
			HasEncryptMetadata:  hasEncryptMeta,
			EncryptRegionOffset: encOff,
			EncryptRegionLength: encLen,
			Detail:              fmt.Sprintf("Non-PANDA magic: %q", header[:8]),
		}
	}

	hdrSum := binary.LittleEndian.Uint32(header[8:12])
	ver := fmt.Sprintf("%d.%d.%d.%d", header[12], header[13], header[14], header[15])
	fsize := int64(binary.LittleEndian.Uint32(header[16:20]))
	ncls := binary.LittleEndian.Uint32(header[28:32])
	clsoff := int64(binary.LittleEndian.Uint32(header[32:36]))

	sampleCount := int(min(ncls, 16))
	classValid := false
	if fsize == abcSize && ncls > 0 && clsoff+int64(sampleCount*4) <= abcSize {
		tbl, terr := abcReader(clsoff, int64(sampleCount*4))
		if terr == nil && len(tbl) == sampleCount*4 {
			allOK := true
			for i := 0; i < sampleCount; i++ {
				o := int64(binary.LittleEndian.Uint32(tbl[i*4 : i*4+4]))
				if o < 60 || o >= fsize {
					allOK = false
					break
				}
			}
			classValid = allOK
		}
	} else if fsize == abcSize && ncls == 0 {
		classValid = true
	}

	var cksumOK *bool
	if verifyChecksum {
		full, ferr := abcReader(0, abcSize)
		if ferr == nil && len(full) >= 12 {
			ok := adler32.Checksum(full[12:]) == hdrSum
			cksumOK = &ok
		}
	}

	isPlain := classValid
	if verifyChecksum {
		isPlain = classValid && cksumOK != nil && *cksumOK
	}

	var status, detail string
	if isPlain {
		if hasEncryptMeta {
			status = "decrypted"
		} else {
			status = "plaintext"
		}
		ckStr := "skipped"
		if cksumOK != nil {
			if *cksumOK {
				ckStr = "OK"
			} else {
				ckStr = "FAIL"
			}
		}
		detail = fmt.Sprintf("PANDA v%s, %d classes, class_table=OK, adler32=%s", ver, ncls, ckStr)
		if hasEncryptMeta {
			detail += " (originally CodeProtect-wrapped, now decrypted)"
		}
	} else {
		status = "encrypted_codeprotect"
		ckStr := "nil"
		if cksumOK != nil {
			ckStr = fmt.Sprintf("%v", *cksumOK)
		}
		detail = fmt.Sprintf("PANDA header v%s present, but payload is ciphertext (class_table_valid=%v, adler32=%s, clsoff=0x%x)", ver, classValid, ckStr, clsoff)
		if hasEncryptMeta {
			detail += fmt.Sprintf(" [HCIF 0x%x+%d]", encOff, encLen)
		}
	}

	return EncryptionInfo{
		Status:              status,
		HasABC:              true,
		ABCSize:             abcSize,
		ABCVersion:          ver,
		ABCNumClasses:       ncls,
		HasEncryptMetadata:  hasEncryptMeta,
		EncryptRegionOffset: encOff,
		EncryptRegionLength: encLen,
		ClassTableValid:     classValid,
		ChecksumVerified:    cksumOK,
		Detail:              detail,
	}
}

func detectFrameworks(nativeLibs []NativeLibInfo, namesSet map[string]struct{}, modMap map[string]any) []string {
	found := make(map[string]struct{})
	if strVal(modMap, "compileMode") == "esmodule" {
		found["ArkTS/ArkUI"] = struct{}{}
	}
	if _, ok := namesSet["ets/modules.abc"]; ok {
		found["ArkTS/ArkUI"] = struct{}{}
	}
	for _, lib := range nativeLibs {
		ln := strings.ToLower(lib.Name)
		if strings.Contains(ln, "flutter") {
			found["Flutter"] = struct{}{}
		}
		if strings.Contains(ln, "rnoh") || strings.Contains(ln, "react_nativemodule") || strings.Contains(ln, "hermes") || strings.Contains(ln, "jsi") {
			found["ReactNative-OHOS"] = struct{}{}
		}
		if strings.Contains(ln, "cangjie") || strings.HasPrefix(ln, "libcj") {
			found["Cangjie"] = struct{}{}
		}
		if strings.Contains(ln, "taro") {
			found["Taro"] = struct{}{}
		}
		if strings.Contains(ln, "xlog") || strings.Contains(ln, "mmkv") {
			found["Commercial-Native-SDK"] = struct{}{}
		}
	}
	for n := range namesSet {
		if strings.Contains(n, "flutter_assets") {
			found["Flutter"] = struct{}{}
			break
		}
	}
	res := make([]string, 0, len(found))
	for k := range found {
		res = append(res, k)
	}
	sort.Strings(res)
	return res
}

func normalizeResourcePath(val, moduleName string, namesSet map[string]struct{}) string {
	if val == "" {
		return ""
	}
	if _, ok := namesSet[val]; ok {
		return val
	}
	prefix := moduleName + "/"
	if strings.HasPrefix(val, prefix) {
		trimmed := strings.TrimPrefix(val, prefix)
		if _, ok := namesSet[trimmed]; ok {
			return trimmed
		}
	}
	if idx := strings.Index(val, "resources/"); idx >= 0 {
		sub := val[idx:]
		if _, ok := namesSet[sub]; ok {
			return sub
		}
	}
	return val
}

func isRaster(p string) bool {
	lp := strings.ToLower(p)
	return strings.HasSuffix(lp, ".png") || strings.HasSuffix(lp, ".webp") || strings.HasSuffix(lp, ".jpg") || strings.HasSuffix(lp, ".jpeg")
}

func resolveIconAsset(
	readEntry func(string) ([]byte, error),
	namesSet map[string]struct{},
	resIndex *ResourceIndex,
	iconRef string,
	iconID uint32,
	moduleName string,
) (string, string) {
	rawPath := resIndex.ResolveRef(iconRef, iconID, false)
	norm := normalizeResourcePath(rawPath, moduleName, namesSet)
	best := ""
	if norm != "" {
		if _, ok := namesSet[norm]; ok {
			if isRaster(norm) {
				best = norm
			} else if strings.HasSuffix(strings.ToLower(norm), ".json") {
				if raw, err := readEntry(norm); err == nil {
					var obj map[string]any
					if json.Unmarshal(raw, &obj) == nil {
						li := mapVal(obj, "layered-image")
						if len(li) == 0 {
							li = mapVal(obj, "layered_image")
						}
						for _, k := range []string{"foreground", "background"} {
							if ref := strVal(li, k); ref != "" {
								sub := normalizeResourcePath(resIndex.ResolveRef(ref, 0, false), moduleName, namesSet)
								if _, ok := namesSet[sub]; ok && isRaster(sub) {
									best = sub
									break
								}
							}
						}
					}
				}
			}
		}
	}
	if best == "" {
		for _, fb := range []string{"app_icon", "icon", "layered_image", "app_icon_foreground"} {
			fn := normalizeResourcePath(resIndex.ResolveRef("$media:"+fb, 0, false), moduleName, namesSet)
			if _, ok := namesSet[fn]; ok && isRaster(fn) {
				best = fn
				break
			}
		}
	}
	return norm, best
}

func encryptionRank(status string) int {
	switch status {
	case "plaintext":
		return 4
	case "decrypted":
		return 3
	case "no_abc":
		return 2
	case "encrypted_codeprotect":
		return 1
	default:
		return 0
	}
}

func topoSortModules(modules map[string]*HapModuleInfo, bundleName string) ([]string, []map[string]string) {
	var missing []map[string]string
	visited := make(map[string]int, len(modules))
	order := make([]string, 0, len(modules))

	var dfs func(string)
	dfs = func(name string) {
		if visited[name] != 0 {
			return
		}
		visited[name] = 1
		mod := modules[name]
		for _, dep := range mod.Dependencies {
			if dep.BundleName != "" && dep.BundleName != bundleName {
				missing = append(missing, map[string]string{
					"requiredBy": name,
					"bundleName": dep.BundleName,
					"moduleName": dep.ModuleName,
					"kind":       "external_hsp",
				})
			} else if _, ok := modules[dep.ModuleName]; ok {
				dfs(dep.ModuleName)
			} else if dep.ModuleName != "" {
				bn := dep.BundleName
				if bn == "" {
					bn = bundleName
				}
				missing = append(missing, map[string]string{
					"requiredBy": name,
					"bundleName": bn,
					"moduleName": dep.ModuleName,
					"kind":       "missing_local_hsp",
				})
			}
		}
		visited[name] = 2
		order = append(order, name)
	}

	keys := make([]string, 0, len(modules))
	for k := range modules {
		keys = append(keys, k)
	}
	typePrio := func(t string) int {
		switch t {
		case "shared":
			return 0
		case "entry":
			return 2
		default:
			return 1
		}
	}
	sort.Slice(keys, func(i, j int) bool {
		pi, pj := typePrio(modules[keys[i]].ModuleType), typePrio(modules[keys[j]].ModuleType)
		if pi != pj {
			return pi < pj
		}
		return keys[i] < keys[j]
	})
	for _, k := range keys {
		dfs(k)
	}
	return order, missing
}

// ExtractBundle unpacks all modules into outDir/<module_name>/ safely (preventing zip-slip)
// with a cross-process flock so concurrent containers of the same bundle never race.
func ExtractBundle(bundle *AppBundle, outDir string, overwrite bool) (string, error) {
	dst, err := filepath.Abs(expandUser(outDir))
	if err != nil {
		return "", err
	}
	if err := os.MkdirAll(filepath.Dir(dst), 0o755); err != nil {
		return "", err
	}
	lockPath := dst + ".extract.lock"
	if lf, lerr := os.OpenFile(lockPath, os.O_CREATE|os.O_RDWR, 0o644); lerr == nil {
		_ = syscall.Flock(int(lf.Fd()), syscall.LOCK_EX)
		defer func() {
			_ = syscall.Flock(int(lf.Fd()), syscall.LOCK_UN)
			_ = lf.Close()
		}()
	}
	if overwrite {
		_ = os.RemoveAll(dst)
	}
	if err := os.MkdirAll(dst, 0o755); err != nil {
		return "", err
	}

	for _, modName := range bundle.LoadOrder {
		mod := bundle.Modules[modName]
		modDir := filepath.Join(dst, modName)
		stampPath := filepath.Join(modDir, ".hapsim-src-stamp")
		wantStamp := computeModuleSourceStamp(mod)
		if !overwrite && fileExists(filepath.Join(modDir, "module.json")) {
			if wantStamp == "" {
				continue
			}
			if curStamp, serr := os.ReadFile(stampPath); serr == nil && strings.TrimSpace(string(curStamp)) == wantStamp {
				continue
			}
			if !fileExists(stampPath) {
				// Backfill stamp for pre-existing unpacked dirs whose source hasn't changed,
				// unless the source file is newer than the unpacked module.json.
				if !isSourceNewerThan(mod.SourcePath, filepath.Join(modDir, "module.json")) {
					_ = os.WriteFile(stampPath, []byte(wantStamp+"\n"), 0o644)
					continue
				}
			}
			// Source package changed: wipe stale extracted directory before re-extracting.
			_ = os.RemoveAll(modDir)
		}
		if err := os.MkdirAll(modDir, 0o755); err != nil {
			return "", err
		}
		switch mod.SourceKind {
		case "unpacked_dir":
			if err := copyDir(mod.SourcePath, modDir); err != nil {
				return "", err
			}
		case "app_member":
			outer, err := zip.OpenReader(mod.SourcePath)
			if err != nil {
				return "", err
			}
			var innerRaw []byte
			for _, f := range outer.File {
				if f.Name == mod.MemberInApp {
					innerRaw, err = readZipFile(f)
					break
				}
			}
			_ = outer.Close()
			if err != nil {
				return "", err
			}
			inner, err := zip.NewReader(bytes.NewReader(innerRaw), int64(len(innerRaw)))
			if err != nil {
				return "", err
			}
			if err := safeExtractZip(inner, modDir); err != nil {
				return "", err
			}
		default:
			zr, err := zip.OpenReader(mod.SourcePath)
			if err != nil {
				return "", err
			}
			err = safeExtractZip(&zr.Reader, modDir)
			_ = zr.Close()
			if err != nil {
				return "", err
			}
		}
		if wantStamp != "" {
			_ = os.WriteFile(stampPath, []byte(wantStamp+"\n"), 0o644)
		}
	}

	manifestBytes, err := json.MarshalIndent(bundle, "", "  ")
	if err == nil {
		_ = os.WriteFile(filepath.Join(dst, "hapsim-bundle.json"), manifestBytes, 0o644)
	}
	return dst, nil
}

// MergeWorkspaceMetadata writes per-module buildConfig.json, entry loader.json, and merges
// HSP pkgContextInfo.json into entry/pkgContextInfo.json (handling normalized OhmUrls).
func MergeWorkspaceMetadata(bundle *AppBundle, workRoot string, modDirs map[string]string) (string, error) {
	entry := bundle.GetEntry()
	if entry == nil {
		return "", errors.New("bundle has no entry module")
	}
	entryDir := modDirs[entry.ModuleName]
	if entryDir == "" {
		return "", fmt.Errorf("missing unpacked dir for entry module %s", entry.ModuleName)
	}

	// Ensure module.json has compileMode=esmodule (only edit non-symlink copy).
	mjPath := filepath.Join(entryDir, "module.json")
	if fi, err := os.Lstat(mjPath); err == nil && fi.Mode()&os.ModeSymlink == 0 {
		if raw, err := os.ReadFile(mjPath); err == nil {
			var mj map[string]any
			if json.Unmarshal(raw, &mj) == nil {
				modObj := mapVal(mj, "module")
				if strVal(modObj, "compileMode") != "esmodule" {
					modObj["compileMode"] = "esmodule"
					mj["module"] = modObj
					if out, err := json.MarshalIndent(mj, "", "  "); err == nil {
						_ = os.WriteFile(mjPath, out, 0o644)
					}
				}
			}
		}
	}

	// Per-module .preview/config/buildConfig.json
	for _, mname := range bundle.LoadOrder {
		mdir := modDirs[mname]
		bcPath := filepath.Join(mdir, ".preview", "config", "buildConfig.json")
		if !fileExists(bcPath) {
			_ = os.MkdirAll(filepath.Dir(bcPath), 0o755)
			bc := map[string]string{
				"aceModuleBuild": filepath.Join(mdir, "ets"),
				"aceModuleRoot":  mdir,
				"appResource":    filepath.Join(mdir, "resources.index"),
			}
			if raw, err := json.MarshalIndent(bc, "", "  "); err == nil {
				_ = os.WriteFile(bcPath, raw, 0o644)
			}
		}
	}

	// Detect Normalized OhmUrl in entry ets/modules.abc
	var normPkg, normEntryPath, normVer string
	hasNormMatch := false
	abcPath := filepath.Join(entryDir, "ets", "modules.abc")
	if rawABC, err := os.ReadFile(abcPath); err == nil {
		reStr := regexp.QuoteMeta(bundle.BundleName+"&") + `([^/\x00&]+)/([^&\x00]*?)ets/[^&\x00;]+&([0-9A-Za-z._-]*)`
		if re, rerr := regexp.Compile(reStr); rerr == nil {
			if m := re.FindSubmatch(rawABC); len(m) == 4 {
				hasNormMatch = true
				normPkg = string(m[1])
				normEntryPath = string(m[2])
				normVer = string(m[3])
			}
		}
	}
	usesNorm := hasNormMatch || fileExists(filepath.Join(entryDir, "pkgContextInfo.json"))
	if !usesNorm {
		for _, mname := range bundle.LoadOrder {
			if fileExists(filepath.Join(modDirs[mname], "pkgContextInfo.json")) {
				usesNorm = true
				break
			}
		}
	}

	// Write entry loader.json
	loaderPath := filepath.Join(entryDir, "loader.json")
	if fi, err := os.Lstat(loaderPath); err != nil || fi.Mode()&os.ModeSymlink == 0 {
		modPathMap := make(map[string]string, len(bundle.LoadOrder))
		hspResMap := make(map[string]string)
		hspOhmMap := make(map[string]string)
		for _, mname := range bundle.LoadOrder {
			m := bundle.Modules[mname]
			mdir := modDirs[mname]
			modPathMap[mname] = mdir
			if m.ModuleType == "shared" {
				hspResMap[mname] = filepath.Join(mdir, "ResourceTable.txt")
				if usesNorm {
					ver := m.VersionName
					if ver == "" {
						ver = bundle.VersionName
					}
					hspOhmMap[mname] = fmt.Sprintf("@normalized:N&%s&%s&%s/Index&%s", mname, bundle.BundleName, mname, ver)
				} else {
					hspOhmMap[mname] = fmt.Sprintf("@bundle:%s/%s/Index", bundle.BundleName, mname)
				}
			}
		}
		loaderObj := map[string]any{
			"modulePathMap":        modPathMap,
			"hspResourcesMap":      hspResMap,
			"hspNameOhmMap":        hspOhmMap,
			"harNameOhmMap":        map[string]any{},
			"projectRootPath":      workRoot,
			"moduleName":           entry.ModuleName,
			"compileMode":          "esmodule",
			"packageManagerType":   "ohpm",
			"compileEntry":         []string{},
			"otherCompileFiles":    []string{},
			"dynamicImportLibInfo": map[string]any{},
			"routerMap":            map[string]any{},
			"anBuildOutPut":        filepath.Join(entryDir, "ets"),
			"anBuildMode":          "type",
			"patchConfig":          map[string]string{"modeName": "hotReload"},
		}
		if raw, err := json.MarshalIndent(loaderObj, "", "  "); err == nil {
			_ = os.WriteFile(loaderPath, raw, 0o644)
		}
	}

	// Generate or merge pkgContextInfo.json
	pkgCtxPath := filepath.Join(entryDir, "pkgContextInfo.json")
	if !fileExists(pkgCtxPath) && hasNormMatch {
		pkgInfo := make(map[string]any, len(bundle.LoadOrder))
		for _, mname := range bundle.LoadOrder {
			m := bundle.Modules[mname]
			pname := m.PackageName
			if mname == entry.ModuleName {
				pname = normPkg
			} else if pname == "" {
				pname = m.ModuleName
			}
			pkgInfo[pname] = map[string]any{
				"packageName":     pname,
				"bundleName":      bundle.BundleName,
				"moduleName":      m.ModuleName,
				"version":         normVer,
				"entryPath":       normEntryPath,
				"isSO":            false,
				"dependencyAlias": "",
			}
		}
		if raw, err := json.MarshalIndent(pkgInfo, "", "  "); err == nil {
			_ = os.WriteFile(pkgCtxPath, raw, 0o644)
		}
	}

	if len(bundle.LoadOrder) > 1 {
		if fi, err := os.Lstat(pkgCtxPath); err == nil && fi.Mode()&os.ModeSymlink == 0 {
			if raw, err := os.ReadFile(pkgCtxPath); err == nil {
				var merged map[string]any
				if json.Unmarshal(raw, &merged) == nil && merged != nil {
					added := 0
					for _, mname := range bundle.LoadOrder {
						if mname == entry.ModuleName {
							continue
						}
						hspPkgPath := filepath.Join(modDirs[mname], "pkgContextInfo.json")
						hraw, herr := os.ReadFile(hspPkgPath)
						if herr != nil {
							continue
						}
						var hspPkg map[string]any
						if json.Unmarshal(hraw, &hspPkg) != nil {
							continue
						}
						for k, v := range hspPkg {
							if _, exists := merged[k]; exists {
								continue
							}
							vm, ok := v.(map[string]any)
							if !ok {
								continue
							}
							cp := make(map[string]any, len(vm)+1)
							for ik, iv := range vm {
								cp[ik] = iv
							}
							if strVal(cp, "moduleName") == "" && !boolVal(cp, "isSO") {
								cp["moduleName"] = mname
							}
							merged[k] = cp
							added++
						}
					}
					if added > 0 {
						if out, err := json.MarshalIndent(merged, "", "  "); err == nil {
							_ = os.WriteFile(pkgCtxPath, out, 0o644)
						}
					}
				}
			}
		}
	}

	return loaderPath, nil
}

// FormatInspectSummary formats a human-readable bundle report matching `hapsim inspect`.
func FormatInspectSummary(b *AppBundle) string {
	var sb strings.Builder
	fmt.Fprintf(&sb, "Bundle:      %s\n", b.BundleName)
	fmt.Fprintf(&sb, "App Label:   %s\n", b.AppLabel)
	fmt.Fprintf(&sb, "Version:     %s (code %d)\n", b.VersionName, b.VersionCode)
	mainAb := b.MainAbility
	if mainAb == "" {
		mainAb = "(none)"
	}
	fmt.Fprintf(&sb, "Entry:       %s / %s\n", b.EntryModule, mainAb)
	fw := strings.Join(b.FrameworksDetected, ", ")
	if fw == "" {
		fw = "Unknown"
	}
	fmt.Fprintf(&sb, "Frameworks:  %s\n", fw)
	if b.AllPlaintext {
		sb.WriteString("Plaintext:   YES (runnable)\n")
	} else {
		sb.WriteString("Plaintext:   NO (contains encrypted modules)\n")
	}
	fmt.Fprintf(&sb, "Modules (%d), load order: %s\n", len(b.Modules), strings.Join(b.LoadOrder, " -> "))

	for _, mname := range b.LoadOrder {
		m := b.Modules[mname]
		szMB := float64(m.FileSize) / (1024.0 * 1024.0)
		fmt.Fprintf(&sb, "  - [%-7s] %s (%.1f MB) | abc=%s (%d cls) | .so=%d | res=%d\n",
			m.ModuleType, m.ModuleName, szMB, m.Encryption.Status, m.Encryption.ABCNumClasses, len(m.NativeLibs), m.ResourceCount)
		if len(m.Abilities) > 0 {
			limit := min(len(m.Abilities), 8)
			parts := make([]string, 0, limit)
			for i := 0; i < limit; i++ {
				a := m.Abilities[i]
				if a.IsMain {
					parts = append(parts, a.Name+"*")
				} else {
					parts = append(parts, a.Name)
				}
			}
			line := strings.Join(parts, ", ")
			if len(m.Abilities) > 8 {
				line += fmt.Sprintf(" (+%d more)", len(m.Abilities)-8)
			}
			fmt.Fprintf(&sb, "      abilities: %s\n", line)
		}
		if len(m.Dependencies) > 0 {
			ds := make([]string, 0, len(m.Dependencies))
			for _, d := range m.Dependencies {
				ds = append(ds, d.ModuleName)
			}
			fmt.Fprintf(&sb, "      depends:   %s\n", strings.Join(ds, ", "))
		}
		if len(m.NativeLibs) > 0 {
			limit := min(len(m.NativeLibs), 6)
			ls := make([]string, 0, limit)
			for i := 0; i < limit; i++ {
				ls = append(ls, m.NativeLibs[i].Name)
			}
			line := strings.Join(ls, ", ")
			if len(m.NativeLibs) > 6 {
				line += fmt.Sprintf(" (+%d more)", len(m.NativeLibs)-6)
			}
			fmt.Fprintf(&sb, "      libs:      %s\n", line)
			if len(m.NativeLibDirs) > 1 {
				fmt.Fprintf(&sb, "      lib_dirs:  %s\n", strings.Join(m.NativeLibDirs, ", "))
			}
		}
		if m.Encryption.Status != "plaintext" && m.Encryption.Status != "decrypted" && m.Encryption.Status != "no_abc" {
			fmt.Fprintf(&sb, "      WARNING:   %s\n", m.Encryption.Detail)
		}
	}

	if len(b.MissingDependencies) > 0 {
		fmt.Fprintf(&sb, "Missing Dependencies (%d):\n", len(b.MissingDependencies))
		for _, md := range b.MissingDependencies {
			fmt.Fprintf(&sb, "  ! %s -> %s:%s (%s)\n", md["requiredBy"], md["bundleName"], md["moduleName"], md["kind"])
		}
	}
	if len(b.SkippedDuplicates) > 0 {
		fmt.Fprintf(&sb, "Deduplicated Modules (%d):\n", len(b.SkippedDuplicates))
		for _, sk := range b.SkippedDuplicates {
			fmt.Fprintf(&sb, "  * %s: kept %s (%s), skipped %s (%s)\n",
				sk["module"], filepath.Base(sk["kept"]), sk["keptStatus"], filepath.Base(sk["skipped"]), sk["skippedStatus"])
		}
	}
	return strings.TrimRight(sb.String(), "\n")
}

// --- helpers ---

func readZipFile(f *zip.File) ([]byte, error) {
	rc, err := f.Open()
	if err != nil {
		return nil, err
	}
	defer rc.Close()
	return io.ReadAll(rc)
}

func safeExtractZip(zr *zip.Reader, destDir string) error {
	base, err := filepath.Abs(destDir)
	if err != nil {
		return err
	}
	prefix := base + string(os.PathSeparator)
	for _, f := range zr.File {
		target := filepath.Clean(filepath.Join(base, filepath.FromSlash(f.Name)))
		if target != base && !strings.HasPrefix(target, prefix) {
			continue
		}
		if f.FileInfo().IsDir() {
			if err := os.MkdirAll(target, 0o755); err != nil {
				return err
			}
			continue
		}
		if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
			return err
		}
		rc, err := f.Open()
		if err != nil {
			return err
		}
		out, err := os.OpenFile(target, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644)
		if err != nil {
			_ = rc.Close()
			return err
		}
		_, cerr := io.Copy(out, rc)
		_ = rc.Close()
		if werr := out.Close(); cerr == nil {
			cerr = werr
		}
		if cerr != nil {
			return cerr
		}
	}
	return nil
}

func copyDir(src, dst string) error {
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
		if err := os.MkdirAll(filepath.Dir(target), 0o755); err != nil {
			return err
		}
		in, err := os.Open(p)
		if err != nil {
			return err
		}
		defer in.Close()
		out, err := os.OpenFile(target, os.O_CREATE|os.O_WRONLY|os.O_TRUNC, 0o644)
		if err != nil {
			return err
		}
		_, cerr := io.Copy(out, in)
		if werr := out.Close(); cerr == nil {
			cerr = werr
		}
		return cerr
	})
}

func expandUser(p string) string {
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

func mapVal(m map[string]any, k string) map[string]any {
	if m == nil {
		return map[string]any{}
	}
	if v, ok := m[k].(map[string]any); ok && v != nil {
		return v
	}
	return map[string]any{}
}

func strVal(m map[string]any, k string) string {
	if m == nil {
		return ""
	}
	if v, ok := m[k].(string); ok {
		return v
	}
	return ""
}

func intVal(m map[string]any, k string) int {
	if m == nil {
		return 0
	}
	switch v := m[k].(type) {
	case float64:
		return int(v)
	case int:
		return v
	case int64:
		return int(v)
	}
	return 0
}

func boolVal(m map[string]any, k string) bool {
	if m == nil {
		return false
	}
	if v, ok := m[k].(bool); ok {
		return v
	}
	return false
}

func strSlice(v any) []string {
	arr, ok := v.([]any)
	if !ok {
		return nil
	}
	out := make([]string, 0, len(arr))
	for _, item := range arr {
		if s, ok := item.(string); ok {
			out = append(out, s)
		}
	}
	return out
}

func anyToString(v any) string {
	if v == nil {
		return ""
	}
	switch x := v.(type) {
	case string:
		return x
	case float64:
		if x == float64(int64(x)) {
			return fmt.Sprintf("%d", int64(x))
		}
		return fmt.Sprintf("%g", x)
	default:
		return fmt.Sprintf("%v", x)
	}
}

func computeModuleSourceStamp(mod *HapModuleInfo) string {
	if mod == nil || mod.SourcePath == "" || mod.SourceKind == "unpacked_dir" {
		return ""
	}
	st, err := os.Stat(mod.SourcePath)
	if err != nil {
		return ""
	}
	return fmt.Sprintf("%s|%s|%d|%d", mod.SourceKind, mod.MemberInApp, st.Size(), st.ModTime().UnixNano())
}

func isSourceNewerThan(srcPath, dstPath string) bool {
	if srcPath == "" || dstPath == "" {
		return false
	}
	sSt, err1 := os.Stat(srcPath)
	dSt, err2 := os.Stat(dstPath)
	if err1 != nil || err2 != nil {
		return false
	}
	return sSt.ModTime().After(dSt.ModTime())
}
