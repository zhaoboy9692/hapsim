package control

import (
	"bytes"
	"encoding/json"
	"fmt"
	"image"
	"image/color"
	"image/png"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"hapsim/internal/manager"
)

func TestControlServerProtocolLeaseAndCSRF(t *testing.T) {
	// macOS sockaddr_un.sun_path max length is 104 bytes; use a short /tmp dir for Unix socket tests.
	tmp, err := os.MkdirTemp("/tmp", "hsctl-")
	if err != nil {
		t.Fatal(err)
	}
	defer os.RemoveAll(tmp)
	unixSock := filepath.Join(tmp, "c.sock")

	srv := NewServer(func(verb, arg string) string {
		switch verb {
		case "ping":
			return "pong"
		case "tap":
			return "ok " + arg
		case "quit":
			return "ok"
		default:
			return "echo:" + verb + ":" + arg
		}
	}, 0, "127.0.0.1", unixSock)

	port, upath, err := srv.Start()
	if err != nil {
		t.Fatalf("Start failed: %v", err)
	}
	defer srv.Stop()

	// 1. TCP & Unix basic commands
	reps, err := SendCommands([]string{"ping", "tap 100 200"}, port, "", "127.0.0.1", "", 5*time.Second)
	if err != nil || len(reps) != 2 || reps[0].Reply != "pong" || reps[1].Reply != "ok 100 200" {
		t.Fatalf("unexpected TCP replies: %+v err=%v", reps, err)
	}
	ureps, err := SendCommands([]string{"ping"}, 0, upath, "", "", 5*time.Second)
	if err != nil || len(ureps) != 1 || ureps[0].Reply != "pong" {
		t.Fatalf("unexpected Unix replies: %+v err=%v", ureps, err)
	}

	// 2. Write lease enforcement
	c1, err := SendCommands([]string{"claim"}, port, "", "127.0.0.1", "", 5*time.Second)
	if err != nil || !strings.HasPrefix(c1[0].Reply, "ok ") {
		t.Fatalf("claim failed: %+v err=%v", c1, err)
	}
	leaseID := strings.TrimPrefix(c1[0].Reply, "ok ")
	c2, err := SendCommands([]string{"tap 1 2"}, port, "", "127.0.0.1", "", 5*time.Second)
	if err != nil || !strings.Contains(c2[0].Reply, "write lease held") {
		t.Fatalf("expected lease denial, got %+v err=%v", c2, err)
	}
	c3, err := SendCommands([]string{"tap 1 2", "claim release"}, port, "", "127.0.0.1", leaseID, 5*time.Second)
	if err != nil || c3[0].Reply != "ok 1 2" || c3[1].Reply != "ok" {
		t.Fatalf("authorized lease failed: %+v err=%v", c3, err)
	}

	// 3. Reject HTTP CSRF attempts on control port
	conn, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", port), 2*time.Second)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	_, _ = conn.Write([]byte("GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"))
	buf := make([]byte, 128)
	n, _ := conn.Read(buf)
	if !strings.Contains(string(buf[:n]), "HTTP requests are refused") {
		t.Fatalf("expected CSRF refusal, got %q", string(buf[:n]))
	}
}

func TestWebBridgeServeShmAndAuth(t *testing.T) {
	tmp := t.TempDir()
	// Create synthetic Rust-compatible HSHM framebuffer
	w, h := 8, 8
	shmPath := filepath.Join(tmp, "test.hshm")
	if err := manager.WriteHSHMFrame(shmPath, w, h, manager.PixelFmtBGRA, 0, 11, make([]byte, w*h*4)); err != nil {
		t.Fatal(err)
	}

	ctlSrv := NewServer(func(verb, arg string) string {
		if verb == "tap" {
			return "ok " + arg
		}
		return `{"bundleName":"com.test.serve"}`
	}, 0, "127.0.0.1", "")
	ctlPort, _, err := ctlSrv.Start()
	if err != nil {
		t.Fatal(err)
	}
	defer ctlSrv.Stop()

	ws, err := NewWebBridgeServer(ServeConfig{
		Bind:        "127.0.0.1",
		Port:        0,
		Token:       "secret123",
		ControlPort: ctlPort,
		ShmPath:     shmPath,
	})
	if err != nil {
		t.Fatal(err)
	}
	httpPort, err := ws.Start()
	if err != nil {
		t.Fatal(err)
	}
	defer ws.Close()

	base := fmt.Sprintf("http://127.0.0.1:%d", httpPort)
	// Unauthorized request must get 401
	resp, err := http.Get(base + "/frame.png")
	if err != nil {
		t.Fatal(err)
	}
	_ = resp.Body.Close()
	if resp.StatusCode != http.StatusUnauthorized {
		t.Fatalf("expected 401 without token, got %d", resp.StatusCode)
	}

	// Authorized /frame.png must return valid PNG read directly from HSHM
	resp, err = http.Get(base + "/frame.png?token=secret123")
	if err != nil {
		t.Fatal(err)
	}
	body, _ := io.ReadAll(resp.Body)
	_ = resp.Body.Close()
	if resp.StatusCode != 200 || resp.Header.Get("X-Hapsim-Shm") != "HSHM" {
		t.Fatalf("unexpected /frame.png response: status=%d hdr=%q", resp.StatusCode, resp.Header.Get("X-Hapsim-Shm"))
	}
	if _, err := png.Decode(bytes.NewReader(body)); err != nil {
		t.Fatalf("invalid PNG from /frame.png: %v", err)
	}

	// Authorized /api/input forwards tap
	req, _ := http.NewRequest(http.MethodPost, base+"/api/input", strings.NewReader(`{"action":"tap","x":50,"y":60}`))
	req.Header.Set("Authorization", "Bearer secret123")
	resp, err = http.DefaultClient.Do(req)
	if err != nil {
		t.Fatal(err)
	}
	var res map[string]any
	_ = json.NewDecoder(resp.Body).Decode(&res)
	_ = resp.Body.Close()
	if res["ok"] != true {
		t.Fatalf("expected ok=true from /api/input, got %v", res)
	}
}

func TestMCPHandshakeAndAllowlist(t *testing.T) {
	tmp := t.TempDir()
	mgr := manager.NewManager(tmp)
	mcp := NewMCPServer(mgr, []string{filepath.Join(tmp, "allowed")}, filepath.Join(tmp, "out"), 2, false)

	in := strings.Join([]string{
		`{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25"}}`,
		`{"jsonrpc":"2.0","id":2,"method":"server/discover","params":{}}`,
		`{"jsonrpc":"2.0","id":3,"method":"tools/list","params":{}}`,
		`{"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"instances","arguments":{}}}`,
	}, "\n") + "\n"

	var out bytes.Buffer
	if err := mcp.ServeStdio(strings.NewReader(in), &out); err != nil {
		t.Fatalf("ServeStdio failed: %v", err)
	}
	lines := strings.Split(strings.TrimSpace(out.String()), "\n")
	if len(lines) != 4 {
		t.Fatalf("expected 4 JSON-RPC replies, got %d: %s", len(lines), out.String())
	}
	if !strings.Contains(lines[1], mcpModernProto) || !strings.Contains(lines[2], `"screenshot"`) {
		t.Fatalf("unexpected MCP responses: %v", lines)
	}
}

func TestAnalyzePNGDetectsBlackWhiteAndColorful(t *testing.T) {
	tmp := t.TempDir()
	writeSolid := func(name string, c color.RGBA) string {
		img := image.NewRGBA(image.Rect(0, 0, 64, 64))
		for y := 0; y < 64; y++ {
			for x := 0; x < 64; x++ {
				img.SetRGBA(x, y, c)
			}
		}
		p := filepath.Join(tmp, name)
		f, _ := os.Create(p)
		_ = png.Encode(f, img)
		_ = f.Close()
		return p
	}

	faBlack, err := AnalyzePNG(writeSolid("black.png", color.RGBA{0, 0, 0, 255}))
	if err != nil || faBlack.Classification != "blank_black" {
		t.Fatalf("expected blank_black, got %+v err=%v", faBlack, err)
	}
	faWhite, err := AnalyzePNG(writeSolid("white.png", color.RGBA{255, 255, 255, 255}))
	if err != nil || faWhite.Classification != "blank_white" {
		t.Fatalf("expected blank_white, got %+v err=%v", faWhite, err)
	}

	// Colorful varied UI image
	img := image.NewRGBA(image.Rect(0, 0, 64, 64))
	for y := 0; y < 64; y++ {
		for x := 0; x < 64; x++ {
			img.SetRGBA(x, y, color.RGBA{uint8(x * 4), uint8(y * 4), uint8((x + y) * 2), 255})
		}
	}
	colorPath := filepath.Join(tmp, "ui.png")
	f, _ := os.Create(colorPath)
	_ = png.Encode(f, img)
	_ = f.Close()
	faColor, err := AnalyzePNG(colorPath)
	if err != nil || faColor.Classification != "ok" {
		t.Fatalf("expected ok for colorful image, got %+v err=%v", faColor, err)
	}
}

func TestMultiContainerConcurrentControlPortsAndDiscovery(t *testing.T) {
	tmp := t.TempDir()
	const n = 3
	servers := make([]*Server, n)
	ports := make(map[int]bool, n)

	for i := 0; i < n; i++ {
		idx := i
		srv := NewServer(func(verb, arg string) string {
			if verb == "ping" {
				return fmt.Sprintf("pong-%d", idx)
			}
			return "ok"
		}, 0, "127.0.0.1", "")
		port, _, err := srv.Start()
		if err != nil {
			t.Fatalf("container #%d control server failed: %v", i, err)
		}
		defer srv.Stop()
		if ports[port] {
			t.Fatalf("duplicate ephemeral port %d", port)
		}
		ports[port] = true
		servers[i] = srv

		// Publish each concurrent container under distinct work/tmp/<pid>-<seq> dir
		instDir := filepath.Join(tmp, "tmp", fmt.Sprintf("%d-%d", os.Getpid(), i+1))
		if err := os.MkdirAll(instDir, 0o755); err != nil {
			t.Fatal(err)
		}
		_ = os.WriteFile(filepath.Join(instDir, "control.port"), []byte(fmt.Sprintf("%d\n", port)), 0o644)
		_ = os.WriteFile(filepath.Join(instDir, "launch.info"), []byte(fmt.Sprintf("bundle=com.multi.app%d\ndevice=phone\n", i)), 0o644)
	}

	// Verify ListInstances discovers all 3 concurrent containers without collision
	live := ListInstances(tmp)
	if len(live) != n {
		t.Fatalf("expected %d live containers, got %d (%+v)", n, len(live), live)
	}

	// Verify concurrent ping isolation across all 3 containers
	errCh := make(chan error, n)
	for i := 0; i < n; i++ {
		go func(idx int, p int) {
			reps, err := SendCommands([]string{"ping"}, p, "", "127.0.0.1", "", 3*time.Second)
			if err != nil || len(reps) != 1 || reps[0].Reply != fmt.Sprintf("pong-%d", idx) {
				errCh <- fmt.Errorf("container %d mismatch: reps=%+v err=%v", idx, reps, err)
				return
			}
			errCh <- nil
		}(i, servers[i].Port())
	}
	for i := 0; i < n; i++ {
		if err := <-errCh; err != nil {
			t.Fatal(err)
		}
	}
}
