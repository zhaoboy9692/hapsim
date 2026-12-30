package control

import (
	"bytes"
	"context"
	"crypto/subtle"
	"encoding/json"
	"fmt"
	"image"
	"image/jpeg"
	"io"
	"net"
	"net/http"
	"os"
	"strings"
	"sync"
	"time"

	"hapsim/internal/manager"
)

// ServeConfig configures the Go high-concurrency browser streaming & input bridge.
type ServeConfig struct {
	Bind                string
	Port                int
	Token               string
	AllowInsecureRemote bool
	ControlPort         int
	ControlUnix         string
	ShmPath             string
}

// WebBridgeServer serves live PNG / MJPEG frames directly from HSHM/HFB1 shared memory
// and forwards interactive touch/key/swipe commands to the app's control channel.
type WebBridgeServer struct {
	cfg    ServeConfig
	server *http.Server
	ln     net.Listener
	mu     sync.Mutex
	shm    *manager.ShmReader
}

func NewWebBridgeServer(cfg ServeConfig) (*WebBridgeServer, error) {
	if cfg.Bind == "" {
		cfg.Bind = "127.0.0.1"
	}
	isLoopback := cfg.Bind == "127.0.0.1" || cfg.Bind == "localhost" || cfg.Bind == "::1"
	if !isLoopback && cfg.Token == "" && !cfg.AllowInsecureRemote {
		return nil, fmt.Errorf("refusing non-loopback bind %q without --token (or --allow-insecure-remote)", cfg.Bind)
	}
	ws := &WebBridgeServer{cfg: cfg}
	mux := http.NewServeMux()
	mux.HandleFunc("/", ws.withAuth(ws.handleIndex))
	mux.HandleFunc("/frame.png", ws.withAuth(ws.handleFramePNG))
	mux.HandleFunc("/stream.mjpg", ws.withAuth(ws.handleStreamMJPEG))
	mux.HandleFunc("/api/info", ws.withAuth(ws.handleInfo))
	mux.HandleFunc("/api/input", ws.withAuth(ws.handleInput))
	mux.HandleFunc("/api/cmd", ws.withAuth(ws.handleCmd))

	ws.server = &http.Server{
		Handler:           mux,
		ReadHeaderTimeout: 5 * time.Second,
	}
	return ws, nil
}

func (ws *WebBridgeServer) Start() (int, error) {
	ln, err := net.Listen("tcp", fmt.Sprintf("%s:%d", ws.cfg.Bind, ws.cfg.Port))
	if err != nil {
		return 0, err
	}
	ws.ln = ln
	go func() { _ = ws.server.Serve(ln) }()
	return ln.Addr().(*net.TCPAddr).Port, nil
}

func (ws *WebBridgeServer) Close() {
	if ws.server != nil {
		ctx, cancel := context.WithTimeout(context.Background(), 1*time.Second)
		_ = ws.server.Shutdown(ctx)
		cancel()
	}
	ws.mu.Lock()
	if ws.shm != nil {
		_ = ws.shm.Close()
		ws.shm = nil
	}
	ws.mu.Unlock()
}

func (ws *WebBridgeServer) withAuth(next http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if ws.cfg.Token != "" {
			got := r.URL.Query().Get("token")
			if got == "" {
				auth := r.Header.Get("Authorization")
				if strings.HasPrefix(auth, "Bearer ") {
					got = strings.TrimPrefix(auth, "Bearer ")
				}
			}
			if subtle.ConstantTimeCompare([]byte(got), []byte(ws.cfg.Token)) != 1 {
				http.Error(w, "unauthorized", http.StatusUnauthorized)
				return
			}
		}
		next(w, r)
	}
}

func (ws *WebBridgeServer) readShmFrame() (*manager.FrameSnapshot, error) {
	ws.mu.Lock()
	defer ws.mu.Unlock()
	if ws.cfg.ShmPath == "" {
		return nil, os.ErrNotExist
	}
	if ws.shm == nil {
		r, err := manager.OpenShmReader(ws.cfg.ShmPath)
		if err != nil {
			return nil, err
		}
		ws.shm = r
	}
	snap, err := ws.shm.ReadLatest()
	if err != nil {
		// Re-open in case file was replaced/resized
		_ = ws.shm.Close()
		ws.shm = nil
		if r, oerr := manager.OpenShmReader(ws.cfg.ShmPath); oerr == nil {
			ws.shm = r
			snap, err = ws.shm.ReadLatest()
		}
	}
	return snap, err
}

func (ws *WebBridgeServer) handleIndex(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "text/html; charset=utf-8")
	_, _ = io.WriteString(w, `<!doctype html><html><head><meta charset="utf-8"><title>hapsim v2 live</title>
<style>body{margin:0;background:#111;color:#eee;font-family:system-ui;display:flex;flex-direction:column;align-items:center;padding:16px}
img{max-height:85vh;border-radius:16px;box-shadow:0 8px 32px rgba(0,0,0,.6);cursor:pointer;user-select:none}</style></head>
<body><h3>hapsim v2 Go+Rust Live Stream</h3>
<img id="s" src="/frame.png" onclick="tap(event)"/><script>
const img=document.getElementById('s');
setInterval(()=>{img.src='/frame.png?t='+Date.now()},120);
function tap(e){const r=img.getBoundingClientRect();const x=Math.round((e.clientX-r.left)/r.width*img.naturalWidth);const y=Math.round((e.clientY-r.top)/r.height*img.naturalHeight);
fetch('/api/input',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({action:'tap',x,y})});}
</script></body></html>`)
}

func (ws *WebBridgeServer) handleFramePNG(w http.ResponseWriter, r *http.Request) {
	if snap, err := ws.readShmFrame(); err == nil {
		if pngData, perr := snap.EncodePNG(); perr == nil {
			w.Header().Set("Content-Type", "image/png")
			w.Header().Set("Cache-Control", "no-store")
			w.Header().Set("X-Hapsim-Shm", snap.Magic)
			w.Header().Set("X-Hapsim-Seq", fmt.Sprintf("%d", snap.Seq))
			_, _ = w.Write(pngData)
			return
		}
	}
	// Fallback: ask control channel to save a temporary PNG
	tmpF, err := os.CreateTemp("", "hapsim-serve-*.png")
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	tmpPath := tmpF.Name()
	_ = tmpF.Close()
	defer os.Remove(tmpPath)

	reps, err := SendCommands([]string{"shot " + tmpPath}, ws.cfg.ControlPort, ws.cfg.ControlUnix, "127.0.0.1", "", 5*time.Second)
	if err != nil || len(reps) == 0 || strings.HasPrefix(reps[0].Reply, "error:") {
		http.Error(w, "frame unavailable", http.StatusServiceUnavailable)
		return
	}
	raw, err := os.ReadFile(tmpPath)
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "image/png")
	w.Header().Set("Cache-Control", "no-store")
	_, _ = w.Write(raw)
}

func (ws *WebBridgeServer) handleStreamMJPEG(w http.ResponseWriter, r *http.Request) {
	flusher, ok := w.(http.Flusher)
	if !ok {
		http.Error(w, "streaming unsupported", http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "multipart/x-mixed-replace; boundary=hapsimframe")
	w.Header().Set("Cache-Control", "no-store")
	ticker := time.NewTicker(33 * time.Millisecond)
	defer ticker.Stop()
	var lastSeq uint64
	for {
		select {
		case <-r.Context().Done():
			return
		case <-ticker.C:
			snap, err := ws.readShmFrame()
			if err != nil || (snap.Seq > 0 && snap.Seq == lastSeq) {
				continue
			}
			lastSeq = snap.Seq
			jpg, err := encodeSnapshotJPEG(snap, 80)
			if err != nil {
				continue
			}
			fmt.Fprintf(w, "--hapsimframe\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n", len(jpg))
			_, _ = w.Write(jpg)
			_, _ = w.Write([]byte("\r\n"))
			flusher.Flush()
		}
	}
}

func encodeSnapshotJPEG(f *manager.FrameSnapshot, quality int) ([]byte, error) {
	img := image.NewRGBA(image.Rect(0, 0, f.Width, f.Height))
	if f.Format == manager.PixelFmtRGBA {
		for y := 0; y < f.Height; y++ {
			copy(img.Pix[y*img.Stride:y*img.Stride+f.Width*4], f.Pixels[y*f.Stride:y*f.Stride+f.Width*4])
		}
	} else {
		for y := 0; y < f.Height; y++ {
			srcRow := f.Pixels[y*f.Stride : y*f.Stride+f.Width*4]
			dstRow := img.Pix[y*img.Stride : y*img.Stride+f.Width*4]
			for x := 0; x < f.Width*4; x += 4 {
				dstRow[x+0] = srcRow[x+2]
				dstRow[x+1] = srcRow[x+1]
				dstRow[x+2] = srcRow[x+0]
				dstRow[x+3] = 255
			}
		}
	}
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, img, &jpeg.Options{Quality: quality}); err != nil {
		return nil, err
	}
	return buf.Bytes(), nil
}

func (ws *WebBridgeServer) handleInfo(w http.ResponseWriter, r *http.Request) {
	reps, err := SendCommands([]string{"info"}, ws.cfg.ControlPort, ws.cfg.ControlUnix, "127.0.0.1", "", 5*time.Second)
	if err != nil || len(reps) == 0 {
		http.Error(w, "control unreachable", http.StatusBadGateway)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_, _ = w.Write([]byte(reps[0].Reply))
}

func (ws *WebBridgeServer) handleInput(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST required", http.StatusMethodNotAllowed)
		return
	}
	var req struct {
		Action string  `json:"action"`
		X      float64 `json:"x"`
		Y      float64 `json:"y"`
		X2     float64 `json:"x2"`
		Y2     float64 `json:"y2"`
		MS     int     `json:"ms"`
		Text   string  `json:"text"`
		Key    string  `json:"key"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	var cmd string
	switch strings.ToLower(req.Action) {
	case "tap":
		cmd = fmt.Sprintf("tap %.1f %.1f", req.X, req.Y)
	case "swipe":
		ms := req.MS
		if ms <= 0 {
			ms = 240
		}
		cmd = fmt.Sprintf("swipe %.1f %.1f %.1f %.1f %d", req.X, req.Y, req.X2, req.Y2, ms)
	case "text", "type":
		cmd = "text " + req.Text
	case "key":
		cmd = "key " + req.Key
	case "back":
		cmd = "back"
	case "home":
		cmd = "home"
	default:
		http.Error(w, "unknown action: "+req.Action, http.StatusBadRequest)
		return
	}
	reps, err := SendCommands([]string{cmd}, ws.cfg.ControlPort, ws.cfg.ControlUnix, "127.0.0.1", "", 10*time.Second)
	if err != nil || len(reps) == 0 {
		http.Error(w, fmt.Sprintf("control error: %v", err), http.StatusBadGateway)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(map[string]any{"ok": !strings.HasPrefix(reps[0].Reply, "error:"), "reply": reps[0].Reply})
}

func (ws *WebBridgeServer) handleCmd(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST required", http.StatusMethodNotAllowed)
		return
	}
	var req struct {
		Cmd string `json:"cmd"`
	}
	if err := json.NewDecoder(r.Body).Decode(&req); err != nil || strings.TrimSpace(req.Cmd) == "" {
		http.Error(w, "cmd required", http.StatusBadRequest)
		return
	}
	reps, err := SendCommands([]string{req.Cmd}, ws.cfg.ControlPort, ws.cfg.ControlUnix, "127.0.0.1", "", 15*time.Second)
	if err != nil || len(reps) == 0 {
		http.Error(w, fmt.Sprintf("control error: %v", err), http.StatusBadGateway)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(map[string]any{"reply": reps[0].Reply})
}
