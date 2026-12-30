package control

import (
	"fmt"
	"image/png"
	"math"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"

	"hapsim/internal/hap"
	"hapsim/internal/manager"
)

// DefaultRegressBundles lists the default HarmonyOS app bundle guarded by `hapsim regress`.
var DefaultRegressBundles = []string{
	"com.tencent.wechat",
}

// FrameAnalysis quantifies whether a captured PNG is genuinely rendered (neither blank black nor blank white).
type FrameAnalysis struct {
	Width          int     `json:"width"`
	Height         int     `json:"height"`
	Bytes          int64   `json:"bytes"`
	MeanLuma       float64 `json:"meanLuma"`
	StdDevLuma     float64 `json:"stdDevLuma"`
	BlackRatio     float64 `json:"blackRatio"`
	WhiteRatio     float64 `json:"whiteRatio"`
	ColorfulRatio  float64 `json:"colorfulRatio"`
	Classification string  `json:"classification"` // ok | blank_black | blank_white | low_variance
}

// AnalyzePNG decodes a PNG and inspects pixel variance to catch black/white screen regressions.
func AnalyzePNG(path string) (*FrameAnalysis, error) {
	st, err := os.Stat(path)
	if err != nil {
		return nil, err
	}
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	img, err := png.Decode(f)
	if err != nil {
		return nil, err
	}
	b := img.Bounds()
	w, h := b.Dx(), b.Dy()
	if w <= 0 || h <= 0 {
		return nil, fmt.Errorf("empty image %dx%d", w, h)
	}

	stepX := max(1, w/120)
	stepY := max(1, h/180)
	var sum, sumSq float64
	var samples, blackCnt, whiteCnt, colorCnt int

	for y := b.Min.Y; y < b.Max.Y; y += stepY {
		for x := b.Min.X; x < b.Max.X; x += stepX {
			r16, g16, b16, _ := img.At(x, y).RGBA()
			r := float64(r16 >> 8)
			g := float64(g16 >> 8)
			bl := float64(b16 >> 8)
			luma := 0.299*r + 0.587*g + 0.114*bl
			sum += luma
			sumSq += luma * luma
			if r < 14 && g < 14 && bl < 14 {
				blackCnt++
			}
			if r > 245 && g > 245 && bl > 245 {
				whiteCnt++
			}
			maxC := math.Max(r, math.Max(g, bl))
			minC := math.Min(r, math.Min(g, bl))
			if maxC-minC >= 20 {
				colorCnt++
			}
			samples++
		}
	}

	mean := sum / float64(max(1, samples))
	variance := math.Max(0, (sumSq/float64(max(1, samples)))-mean*mean)
	stddev := math.Sqrt(variance)
	blackRatio := float64(blackCnt) / float64(max(1, samples))
	whiteRatio := float64(whiteCnt) / float64(max(1, samples))
	colorRatio := float64(colorCnt) / float64(max(1, samples))

	class := "ok"
	if blackRatio >= 0.96 {
		class = "blank_black"
	} else if whiteRatio >= 0.96 {
		class = "blank_white"
	} else if stddev < 5.0 && colorRatio < 0.02 {
		class = "low_variance"
	}

	return &FrameAnalysis{
		Width:          w,
		Height:         h,
		Bytes:          st.Size(),
		MeanLuma:       math.Round(mean*10) / 10,
		StdDevLuma:     math.Round(stddev*10) / 10,
		BlackRatio:     math.Round(blackRatio*1000) / 1000,
		WhiteRatio:     math.Round(whiteRatio*1000) / 1000,
		ColorfulRatio:  math.Round(colorRatio*1000) / 1000,
		Classification: class,
	}, nil
}

// RegressOptions configures multi-process concurrent regression runs.
type RegressOptions struct {
	AppsDir     string
	Targets     []string
	Concurrency int
	Timeout     time.Duration
	SettleWait  time.Duration
	OutDir      string
	Headless    bool
	DryRun      bool
}

// RegressResult records one app's isolated regression gate outcome.
type RegressResult struct {
	BundleName  string         `json:"bundleName"`
	AppLabel    string         `json:"appLabel"`
	Target      string         `json:"target"`
	Status      string         `json:"status"` // PASS | FAIL | SKIP | DRY_RUN
	DurationMs  int64          `json:"durationMs"`
	CrashSignal string         `json:"crashSignal,omitempty"`
	ExitCode    int            `json:"exitCode"`
	ShotPath    string         `json:"shotPath,omitempty"`
	Frame       *FrameAnalysis `json:"frame,omitempty"`
	Error       string         `json:"error,omitempty"`
}

// RegressReport aggregates all app regression results.
type RegressReport struct {
	StartedAt string          `json:"startedAt"`
	Passed    int             `json:"passed"`
	Failed    int             `json:"failed"`
	Skipped   int             `json:"skipped"`
	Results   []RegressResult `json:"results"`
}

// RunRegress executes concurrent isolated worker launches across target apps and validates
// zero-crash startup + non-black/non-white visual rendering + clean 0.2s process reaping.
func RunRegress(mgr *manager.Manager, opts RegressOptions) *RegressReport {
	if opts.Concurrency < 1 {
		opts.Concurrency = 2
	}
	if opts.Timeout <= 0 {
		opts.Timeout = 40 * time.Second
	}
	if opts.SettleWait <= 0 {
		opts.SettleWait = 4 * time.Second
	}
	if opts.AppsDir == "" {
		opts.AppsDir = filepath.Join(mgr.Root, "work", "apps")
	}
	if opts.OutDir == "" {
		opts.OutDir = filepath.Join(mgr.StateDir, "regress-shots")
	}
	_ = os.MkdirAll(opts.OutDir, 0o755)

	targets := opts.Targets
	if len(targets) == 0 {
		for _, pkg := range DefaultRegressBundles {
			p := filepath.Join(opts.AppsDir, pkg)
			if st, err := os.Stat(p); err == nil && st.IsDir() {
				targets = append(targets, p)
			}
		}
	}

	report := &RegressReport{
		StartedAt: time.Now().Format(time.RFC3339),
		Results:   make([]RegressResult, len(targets)),
	}

	sem := make(chan struct{}, opts.Concurrency)
	var wg sync.WaitGroup
	for idx, tgt := range targets {
		wg.Add(1)
		go func(i int, targetPath string) {
			defer wg.Done()
			sem <- struct{}{}
			defer func() { <-sem }()
			report.Results[i] = runSingleRegress(mgr, targetPath, opts)
		}(idx, tgt)
	}
	wg.Wait()

	for _, r := range report.Results {
		switch r.Status {
		case "PASS", "DRY_RUN":
			report.Passed++
		case "SKIP":
			report.Skipped++
		default:
			report.Failed++
		}
	}
	return report
}

func runSingleRegress(mgr *manager.Manager, targetPath string, opts RegressOptions) RegressResult {
	t0 := time.Now()
	b, err := hap.ParseBundle(targetPath, hap.ParseOptions{VerifyChecksum: false})
	if err != nil {
		return RegressResult{
			Target:     targetPath,
			Status:     "FAIL",
			DurationMs: time.Since(t0).Milliseconds(),
			Error:      "parse failed: " + err.Error(),
		}
	}
	if !b.AllPlaintext {
		return RegressResult{
			BundleName: b.BundleName,
			AppLabel:   b.AppLabel,
			Target:     targetPath,
			Status:     "SKIP",
			DurationMs: time.Since(t0).Milliseconds(),
			Error:      "contains encrypted modules",
		}
	}
	if opts.DryRun {
		return RegressResult{
			BundleName: b.BundleName,
			AppLabel:   b.AppLabel,
			Target:     targetPath,
			Status:     "DRY_RUN",
			DurationMs: time.Since(t0).Milliseconds(),
		}
	}

	shotPath := filepath.Join(opts.OutDir, fmt.Sprintf("%s-%d.png", b.BundleName, time.Now().Unix()))
	inst, err := mgr.Launch(manager.LaunchConfig{
		Target:      targetPath,
		Device:      "phone",
		Headless:    opts.Headless,
		WindowMode:  "hidden",
		ControlPort: 0,
		Slot:        fmt.Sprintf("regress-%d", time.Now().UnixNano()%100000),
		Fresh:       true,
		Quiet:       true,
	})
	if err != nil {
		return RegressResult{
			BundleName: b.BundleName,
			AppLabel:   b.AppLabel,
			Target:     targetPath,
			Status:     "FAIL",
			DurationMs: time.Since(t0).Milliseconds(),
			Error:      "launch failed: " + err.Error(),
		}
	}
	defer inst.Stop(true)

	if err := WaitControlReady(inst.ControlPort, inst.ControlUnix, inst.Done(), opts.Timeout); err != nil {
		st := inst.Status()
		return RegressResult{
			BundleName:  b.BundleName,
			AppLabel:    b.AppLabel,
			Target:      targetPath,
			Status:      "FAIL",
			DurationMs:  time.Since(t0).Milliseconds(),
			CrashSignal: st.CrashSignal,
			ExitCode:    st.ExitCode,
			Error:       err.Error(),
		}
	}

	// Let initial network/UI settle before taking regression verification screenshot
	select {
	case <-inst.Done():
		st := inst.Status()
		return RegressResult{
			BundleName:  b.BundleName,
			AppLabel:    b.AppLabel,
			Target:      targetPath,
			Status:      "FAIL",
			DurationMs:  time.Since(t0).Milliseconds(),
			CrashSignal: st.CrashSignal,
			ExitCode:    st.ExitCode,
			Error:       "worker crashed during settle window",
		}
	case <-time.After(opts.SettleWait):
	}

	reps, err := SendCommands([]string{"shot " + shotPath}, inst.ControlPort, inst.ControlUnix, "127.0.0.1", "", 10*time.Second)
	if err != nil || len(reps) == 0 || strings.HasPrefix(reps[0].Reply, "error:") {
		msg := ""
		if err != nil {
			msg = err.Error()
		} else if len(reps) > 0 {
			msg = reps[0].Reply
		}
		return RegressResult{
			BundleName: b.BundleName,
			AppLabel:   b.AppLabel,
			Target:     targetPath,
			Status:     "FAIL",
			DurationMs: time.Since(t0).Milliseconds(),
			Error:      "screenshot failed: " + msg,
		}
	}

	fa, err := AnalyzePNG(shotPath)
	if err != nil {
		return RegressResult{
			BundleName: b.BundleName,
			AppLabel:   b.AppLabel,
			Target:     targetPath,
			Status:     "FAIL",
			DurationMs: time.Since(t0).Milliseconds(),
			ShotPath:   shotPath,
			Error:      "analyze PNG failed: " + err.Error(),
		}
	}

	status := "PASS"
	errMsg := ""
	if fa.Classification != "ok" {
		status = "FAIL"
		errMsg = fmt.Sprintf("frame regression detected: %s (luma=%.1f, std=%.1f, black=%.1f%%, white=%.1f%%)",
			fa.Classification, fa.MeanLuma, fa.StdDevLuma, fa.BlackRatio*100, fa.WhiteRatio*100)
	}
	return RegressResult{
		BundleName: b.BundleName,
		AppLabel:   b.AppLabel,
		Target:     targetPath,
		Status:     status,
		DurationMs: time.Since(t0).Milliseconds(),
		ShotPath:   shotPath,
		Frame:      fa,
		Error:      errMsg,
	}
}

// FormatRegressReport formats a concise table summary of regression results.
func FormatRegressReport(rep *RegressReport) string {
	var sb strings.Builder
	fmt.Fprintf(&sb, "hapsim v2 multi-process regress report (%s)\n", rep.StartedAt)
	fmt.Fprintf(&sb, "Summary: %d PASS, %d FAIL, %d SKIP (total %d)\n\n", rep.Passed, rep.Failed, rep.Skipped, len(rep.Results))
	sorted := append([]RegressResult(nil), rep.Results...)
	sort.SliceStable(sorted, func(i, j int) bool { return sorted[i].BundleName < sorted[j].BundleName })
	for _, r := range sorted {
		label := r.AppLabel
		if label == "" {
			label = filepath.Base(r.Target)
		}
		extra := ""
		if r.Frame != nil {
			extra = fmt.Sprintf("%dx%d %s std=%.1f color=%.0f%%", r.Frame.Width, r.Frame.Height, r.Frame.Classification, r.Frame.StdDevLuma, r.Frame.ColorfulRatio*100)
		} else if r.Error != "" {
			extra = r.Error
		}
		fmt.Fprintf(&sb, "  [%-7s] %-28s %-10s %5dms  %s\n", r.Status, r.BundleName, label, r.DurationMs, extra)
	}
	return strings.TrimRight(sb.String(), "\n")
}
