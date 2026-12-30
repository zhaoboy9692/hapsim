package engine

import (
	"strings"
	"testing"
)

func TestDeviceProfileResolution(t *testing.T) {
	p, err := ResolveDeviceProfile("phone")
	if err != nil || p.OrigWidth != 1080 || p.OrigHeight != 2340 || p.Width != 1080 || p.Scale != 3.0 {
		t.Fatalf("unexpected phone preset: %+v err=%v", p, err)
	}
	c, err := ResolveDeviceProfile("412x892@2.0")
	if err != nil || c.Width != 412 || c.Height != 892 || c.Scale != 2.0 || c.DensityDPI != 320 {
		t.Fatalf("unexpected custom device: %+v err=%v", c, err)
	}
	rot := p.Rotated("landscape")
	if rot.Width != 2340 || rot.Height != 1080 || rot.Orientation != "landscape" {
		t.Fatalf("unexpected rotated profile: %+v", rot)
	}
}

func TestInspectorTreeParsingAndFormatting(t *testing.T) {
	raw := `{"$type":"Column","$ID":1,"$rect":"[0,0],[1080,2340]","$children":[{"$type":"Text","$ID":2,"$rect":"[100,200],[500,280]","$attrs":{"content":"Clicks: 0"}},{"$type":"Button","$ID":3,"$rect":"[200,400],[600,520]","$attrs":{"label":"Tap Me","clickable":"true"}}]}`
	roots := ParseInspectorTree(raw, 1080, 2340)
	if len(roots) != 1 || len(roots[0].Children) != 2 {
		t.Fatalf("unexpected parsed tree: %+v", roots)
	}
	line := FormatNodesLine(roots)
	if !strings.Contains(line, `text="Clicks: 0"`) || !strings.Contains(line, `clickable text="Tap Me"`) {
		t.Fatalf("unexpected nodes line: %s", line)
	}
	tree := FormatTreeIndented(roots)
	if !strings.Contains(tree, `p3 Button "Tap Me" [200,400,600,520] clickable`) {
		t.Fatalf("unexpected indented tree:\n%s", tree)
	}
}
