package engine

import (
	"fmt"
	"math"
	"regexp"
	"strconv"
	"strings"
)

// DeviceProfile describes a HarmonyOS virtual device screen configuration.
type DeviceProfile struct {
	Name        string
	Width       int     // Host logical/present width (in SHM mode, matches OrigWidth for crisp Retina)
	Height      int     // Host logical/present height
	Scale       float32 // Device pixels per macOS window point
	DensityDPI  int     // Screen density DPI (160=1x, 320=2x, 480=3x)
	DeviceType  string  // phone | foldable | tablet
	Orientation string  // portrait | landscape
	OrigWidth   int     // Previewer -or physical width
	OrigHeight  int     // Previewer -or physical height
}

func (d DeviceProfile) Rotated(orient string) DeviceProfile {
	if orient == d.Orientation {
		return d
	}
	return DeviceProfile{
		Name:        d.Name,
		Width:       d.Height,
		Height:      d.Width,
		Scale:       d.Scale,
		DensityDPI:  d.DensityDPI,
		DeviceType:  d.DeviceType,
		Orientation: orient,
		OrigWidth:   d.OrigHeight,
		OrigHeight:  d.OrigWidth,
	}
}

var devicePresets = map[string]DeviceProfile{
	// Native 1080x2340 @3.0x (360x780pt macOS window) — zero-copy SHM renders full crisp 1080p directly!
	"phone":    {Name: "phone", Width: 1080, Height: 2340, Scale: 3.0, DensityDPI: 480, DeviceType: "phone", Orientation: "portrait", OrigWidth: 1080, OrigHeight: 2340},
	"mate70":   {Name: "mate70", Width: 1216, Height: 2688, Scale: 3.0, DensityDPI: 480, DeviceType: "phone", Orientation: "portrait", OrigWidth: 1216, OrigHeight: 2688},
	"pura70":   {Name: "pura70", Width: 1256, Height: 2760, Scale: 3.0, DensityDPI: 480, DeviceType: "phone", Orientation: "portrait", OrigWidth: 1256, OrigHeight: 2760},
	"foldable": {Name: "foldable", Width: 2240, Height: 2496, Scale: 3.0, DensityDPI: 420, DeviceType: "foldable", Orientation: "portrait", OrigWidth: 2240, OrigHeight: 2496},
	"tablet":   {Name: "tablet", Width: 1920, Height: 1280, Scale: 2.0, DensityDPI: 320, DeviceType: "tablet", Orientation: "landscape", OrigWidth: 1920, OrigHeight: 1280},
}

var customDeviceRe = regexp.MustCompile(`^(\d+)x(\d+)(?:@([0-9.]+))?$`)

// ResolveDeviceProfile parses preset names or "WxH[@scale]".
func ResolveDeviceProfile(spec string) (DeviceProfile, error) {
	low := strings.ToLower(strings.TrimSpace(spec))
	if low == "" {
		low = "phone"
	}
	if p, ok := devicePresets[low]; ok {
		return p, nil
	}
	m := customDeviceRe.FindStringSubmatch(low)
	if len(m) == 4 {
		w, _ := strconv.Atoi(m[1])
		h, _ := strconv.Atoi(m[2])
		sc := float32(1.5)
		if m[3] != "" {
			if f, err := strconv.ParseFloat(m[3], 32); err == nil && f > 0 {
				sc = float32(f)
			}
		}
		if w < 160 {
			w = 160
		}
		if h < 160 {
			h = 160
		}
		if sc < 0.5 {
			sc = 0.5
		}
		orient := "portrait"
		if w > h {
			orient = "landscape"
		}
		dpi := int(math.Round(float64(sc) * 160.0))
		return DeviceProfile{
			Name:        fmt.Sprintf("%dx%d", w, h),
			Width:       w,
			Height:      h,
			Scale:       sc,
			DensityDPI:  dpi,
			DeviceType:  "phone",
			Orientation: orient,
			OrigWidth:   w,
			OrigHeight:  h,
		}, nil
	}
	return DeviceProfile{}, fmt.Errorf("unknown device preset %q (expected phone|mate70|pura70|foldable|tablet|WxH[@scale])", spec)
}

func WindowModeToInt(mode string) int {
	switch strings.ToLower(strings.TrimSpace(mode)) {
	case "nofocus":
		return 1
	case "background":
		return 2
	case "minimized", "minimize":
		return 3
	case "hidden", "hide":
		return 4
	default:
		return 0 // front
	}
}
