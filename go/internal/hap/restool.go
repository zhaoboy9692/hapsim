package hap

import (
	"bytes"
	"encoding/binary"
	"strings"
)

const (
	KeyTypeLanguage    = 0
	KeyTypeRegion      = 1
	KeyTypeResolution  = 2
	KeyTypeDirection   = 3
	KeyTypeDeviceType  = 4
	KeyTypeScript      = 5
	KeyTypeColorMode   = 6
	KeyTypeMCC         = 7
	KeyTypeMNC         = 8
	KeyTypeInputDevice = 9
)

// Qualifier represents a single Restool resource qualifier (type, value).
type Qualifier struct {
	Type  uint32
	Value uint32
}

// ResourceEntry is one decoded record inside OpenHarmony resources.index.
type ResourceEntry struct {
	ResID      uint32
	ResType    uint32
	Name       string
	Value      string
	Qualifiers []Qualifier
}

// ResourceIndex parses both RestoolV1 and RestoolV2 binary resources.index files.
type ResourceIndex struct {
	Version string
	Entries []ResourceEntry
	byID    map[uint32][]ResourceEntry
	byName  map[string][]ResourceEntry
}

func newResourceIndex(version string, entries []ResourceEntry) *ResourceIndex {
	idx := &ResourceIndex{
		Version: version,
		Entries: entries,
		byID:    make(map[uint32][]ResourceEntry, len(entries)),
		byName:  make(map[string][]ResourceEntry, len(entries)),
	}
	for _, e := range entries {
		idx.byID[e.ResID] = append(idx.byID[e.ResID], e)
		idx.byName[e.Name] = append(idx.byName[e.Name], e)
	}
	return idx
}

// ParseResourceIndex decodes an OpenHarmony RestoolV1 or RestoolV2 resources.index blob.
func ParseResourceIndex(data []byte) *ResourceIndex {
	if len(data) < 136 {
		return newResourceIndex("", nil)
	}
	hdr := data[:128]
	if nul := bytes.IndexByte(hdr, 0); nul >= 0 {
		hdr = hdr[:nul]
	}
	version := strings.TrimSpace(string(hdr))

	isV2 := strings.HasPrefix(version, "RestoolV2") ||
		(len(data) >= 144 && !bytes.Equal(data[136:140], []byte("KEYS")) && bytes.Equal(data[140:144], []byte("KEYS")))
	if isV2 {
		return parseResourceIndexV2(data, version)
	}
	return parseResourceIndexV1(data, version)
}

func parseResourceIndexV2(data []byte, version string) *ResourceIndex {
	if len(data) < 140 {
		return newResourceIndex(version, nil)
	}
	keyCount := binary.LittleEndian.Uint32(data[132:136])
	off := 140
	keyParams := make(map[uint32][]Qualifier, keyCount)

	for i := uint32(0); i < keyCount; i++ {
		if off+12 > len(data) || !bytes.Equal(data[off:off+4], []byte("KEYS")) {
			break
		}
		kid := binary.LittleEndian.Uint32(data[off+4 : off+8])
		paramCount := binary.LittleEndian.Uint32(data[off+8 : off+12])
		off += 12
		var params []Qualifier
		if paramCount > 0 && paramCount < 4096 {
			params = make([]Qualifier, 0, paramCount)
		}
		for j := uint32(0); j < paramCount; j++ {
			if off+8 > len(data) {
				break
			}
			kt := binary.LittleEndian.Uint32(data[off : off+4])
			kv := binary.LittleEndian.Uint32(data[off+4 : off+8])
			off += 8
			params = append(params, Qualifier{Type: kt, Value: kv})
		}
		keyParams[kid] = params
	}

	if off+16 > len(data) || !bytes.Equal(data[off:off+4], []byte("IDSS")) {
		return newResourceIndex(version, nil)
	}
	idssSize := int(binary.LittleEndian.Uint32(data[off+4 : off+8]))
	groupCount := binary.LittleEndian.Uint32(data[off+8 : off+12])
	endIDSS := off + idssSize
	if endIDSS > len(data) || endIDSS < off {
		endIDSS = len(data)
	}
	off += 16

	entries := make([]ResourceEntry, 0, 256)
	for g := uint32(0); g < groupCount; g++ {
		if off+12 > endIDSS {
			break
		}
		rtype := binary.LittleEndian.Uint32(data[off : off+4])
		gsize := int(binary.LittleEndian.Uint32(data[off+4 : off+8]))
		gcnt := binary.LittleEndian.Uint32(data[off+8 : off+12])
		goff := off + 12
		nextGroup := off + gsize
		for i := uint32(0); i < gcnt; i++ {
			if goff+12 > endIDSS {
				break
			}
			rid := binary.LittleEndian.Uint32(data[goff : goff+4])
			doff := int(binary.LittleEndian.Uint32(data[goff+4 : goff+8]))
			nlen := int(binary.LittleEndian.Uint32(data[goff+8 : goff+12]))
			goff += 12
			if nlen < 0 || goff+nlen > endIDSS {
				break
			}
			name := string(bytes.TrimRight(data[goff:goff+nlen], "\x00"))
			goff += nlen
			if doff >= 0 && doff+12 <= len(data) {
				vcnt := binary.LittleEndian.Uint32(data[doff+8 : doff+12])
				if vcnt > 64 {
					vcnt = 64
				}
				voff := doff + 12
				for v := uint32(0); v < vcnt; v++ {
					if voff+8 > len(data) {
						break
					}
					kid := binary.LittleEndian.Uint32(data[voff : voff+4])
					soff := int(binary.LittleEndian.Uint32(data[voff+4 : voff+8]))
					voff += 8
					if soff >= 0 && soff+2 <= len(data) {
						slen := int(binary.LittleEndian.Uint16(data[soff : soff+2]))
						if soff+2+slen <= len(data) {
							val := string(bytes.TrimRight(data[soff+2:soff+2+slen], "\x00"))
							entries = append(entries, ResourceEntry{
								ResID:      rid,
								ResType:    rtype,
								Name:       name,
								Value:      val,
								Qualifiers: keyParams[kid],
							})
						}
					}
				}
			}
		}
		if nextGroup > off && nextGroup <= endIDSS {
			off = nextGroup
		} else {
			off = goff
		}
	}
	return newResourceIndex(version, entries)
}

func parseResourceIndexV1(data []byte, version string) *ResourceIndex {
	keyCount := binary.LittleEndian.Uint32(data[132:136])
	off := 136
	type keyRec struct {
		offset int
		params []Qualifier
	}
	keys := make([]keyRec, 0, min(int(keyCount), 256))
	for i := uint32(0); i < keyCount; i++ {
		if off+12 > len(data) || !bytes.Equal(data[off:off+4], []byte("KEYS")) {
			break
		}
		koff := int(binary.LittleEndian.Uint32(data[off+4 : off+8]))
		paramCount := binary.LittleEndian.Uint32(data[off+8 : off+12])
		off += 12
		var params []Qualifier
		if paramCount > 0 && paramCount < 4096 {
			params = make([]Qualifier, 0, paramCount)
		}
		for j := uint32(0); j < paramCount; j++ {
			if off+8 > len(data) {
				break
			}
			kt := binary.LittleEndian.Uint32(data[off : off+4])
			kv := binary.LittleEndian.Uint32(data[off+4 : off+8])
			off += 8
			params = append(params, Qualifier{Type: kt, Value: kv})
		}
		keys = append(keys, keyRec{offset: koff, params: params})
	}

	entries := make([]ResourceEntry, 0, 256)
	for _, k := range keys {
		koff := k.offset
		if koff < 0 || koff+8 > len(data) || !bytes.Equal(data[koff:koff+4], []byte("IDSS")) {
			continue
		}
		cnt := binary.LittleEndian.Uint32(data[koff+4 : koff+8])
		poff := koff + 8
		for i := uint32(0); i < cnt; i++ {
			if poff+8 > len(data) {
				break
			}
			rid := binary.LittleEndian.Uint32(data[poff : poff+4])
			roff := int(binary.LittleEndian.Uint32(data[poff+4 : poff+8]))
			poff += 8
			if roff < 0 || roff+16 > len(data) {
				continue
			}
			rtype := binary.LittleEndian.Uint32(data[roff+4 : roff+8])
			vlen := int(binary.LittleEndian.Uint16(data[roff+12 : roff+14]))
			vStart := roff + 14
			vEnd := vStart + vlen
			if vEnd+2 > len(data) {
				continue
			}
			val := string(bytes.TrimRight(data[vStart:vEnd], "\x00"))
			nlen := int(binary.LittleEndian.Uint16(data[vEnd : vEnd+2]))
			nStart := vEnd + 2
			nEnd := nStart + nlen
			if nEnd > len(data) {
				continue
			}
			name := string(bytes.TrimRight(data[nStart:nEnd], "\x00"))
			entries = append(entries, ResourceEntry{
				ResID:      rid,
				ResType:    rtype,
				Name:       name,
				Value:      val,
				Qualifiers: k.params,
			})
		}
	}
	return newResourceIndex(version, entries)
}

func pickBestEntry(cands []ResourceEntry, preferDark bool) (ResourceEntry, bool) {
	if len(cands) == 0 {
		return ResourceEntry{}, false
	}
	score := func(e ResourceEntry) (int, int) {
		if len(e.Qualifiers) == 0 {
			if preferDark {
				return 1, 0
			}
			return 0, 0
		}
		isDark := false
		isZh := false
		for _, q := range e.Qualifiers {
			if q.Type == KeyTypeColorMode && q.Value == 0 {
				isDark = true
			}
			if q.Type == KeyTypeLanguage && (q.Value == 0x7A68 || q.Value == 0x687A) {
				isZh = true
			}
		}
		if preferDark && isDark {
			return 0, len(e.Qualifiers)
		}
		if isZh {
			return 1, len(e.Qualifiers)
		}
		return 2, len(e.Qualifiers)
	}
	best := cands[0]
	bestP, bestQ := score(best)
	for _, c := range cands[1:] {
		p, q := score(c)
		if p < bestP || (p == bestP && q < bestQ) {
			best, bestP, bestQ = c, p, q
		}
	}
	return best, true
}

// ResolveID resolves a numeric Restool resource ID.
func (r *ResourceIndex) ResolveID(resID uint32, preferDark bool) (string, bool) {
	if r == nil || resID == 0 {
		return "", false
	}
	e, ok := pickBestEntry(r.byID[resID], preferDark)
	if !ok {
		return "", false
	}
	return e.Value, true
}

// ResolveRef resolves a numeric ID or "$type:name" reference.
func (r *ResourceIndex) ResolveRef(ref string, resID uint32, preferDark bool) string {
	if r != nil {
		if v, ok := r.ResolveID(resID, preferDark); ok {
			return v
		}
		if strings.HasPrefix(ref, "$") {
			if idx := strings.IndexByte(ref, ':'); idx > 0 {
				name := ref[idx+1:]
				if e, ok := pickBestEntry(r.byName[name], preferDark); ok {
					return e.Value
				}
			}
		}
	}
	return ref
}
