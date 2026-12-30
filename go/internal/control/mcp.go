package control

import (
	"bufio"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"time"

	"hapsim/internal/manager"
)

const (
	mcpModernProto = "2026-07-28"
	mcpLegacyProto = "2025-11-25"
)

var mcpServerInfo = map[string]string{
	"name":    "hapsim",
	"title":   "hapsim",
	"version": "2.0.0",
}

var validSaveNameRe = regexp.MustCompile(`^[A-Za-z0-9._-]+$`)

// MCPServer is a zero-dependency Go stdio JSON-RPC 2.0 MCP server managing isolated worker processes.
type MCPServer struct {
	AppsDirs     []string
	OutDir       string
	MaxInstances int
	AllowWindow  bool
	Mgr          *manager.Manager

	mu        sync.Mutex
	instances map[string]*manager.Instance
}

func NewMCPServer(mgr *manager.Manager, appsDirs []string, outDir string, maxInstances int, allowWindow bool) *MCPServer {
	if maxInstances < 1 {
		maxInstances = 2
	}
	absApps := make([]string, 0, len(appsDirs))
	for _, d := range appsDirs {
		if a, err := filepath.Abs(d); err == nil {
			absApps = append(absApps, a)
		}
	}
	absOut, _ := filepath.Abs(outDir)
	_ = os.MkdirAll(absOut, 0o755)
	return &MCPServer{
		AppsDirs:     absApps,
		OutDir:       absOut,
		MaxInstances: maxInstances,
		AllowWindow:  allowWindow,
		Mgr:          mgr,
		instances:    make(map[string]*manager.Instance),
	}
}

func (m *MCPServer) CleanupAll() {
	m.mu.Lock()
	list := make([]*manager.Instance, 0, len(m.instances))
	for k, inst := range m.instances {
		list = append(list, inst)
		delete(m.instances, k)
	}
	m.mu.Unlock()
	for _, inst := range list {
		inst.Stop(true)
	}
}

func (m *MCPServer) validatePath(raw string) (string, error) {
	abs, err := filepath.Abs(raw)
	if err != nil {
		return "", err
	}
	if _, err := os.Stat(abs); err != nil {
		return "", fmt.Errorf("HAP target not found: %s", raw)
	}
	if len(m.AppsDirs) > 0 {
		ok := false
		for _, dir := range m.AppsDirs {
			if abs == dir || strings.HasPrefix(abs, dir+string(os.PathSeparator)) {
				ok = true
				break
			}
		}
		if !ok {
			return "", fmt.Errorf("path outside --apps allowlist: %s", abs)
		}
	}
	return abs, nil
}

func (m *MCPServer) pickInstance(id string) (*manager.Instance, error) {
	m.mu.Lock()
	defer m.mu.Unlock()
	for k, inst := range m.instances {
		if !inst.Alive() {
			delete(m.instances, k)
		}
	}
	if id != "" {
		inst, ok := m.instances[id]
		if !ok {
			return nil, fmt.Errorf("unknown instance: %s", id)
		}
		return inst, nil
	}
	if len(m.instances) == 1 {
		for _, inst := range m.instances {
			return inst, nil
		}
	}
	if len(m.instances) == 0 {
		return nil, errors.New("no running instance; call `launch` first")
	}
	return nil, errors.New("multiple instances running; specify `instance`")
}

func mcpToolsSchema() []map[string]any {
	return []map[string]any{
		{"name": "launch", "description": "Launch a HarmonyOS .hap/.hsp/.app in an isolated hapsim worker.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"hap": map[string]any{"type": "string"}, "device": map[string]any{"type": "string"}, "engine": map[string]any{"type": "string"}, "appearance": map[string]any{"type": "string"}, "window": map[string]any{"type": "boolean"}, "fresh": map[string]any{"type": "boolean"}}, "required": []string{"hap"}}},
		{"name": "instances", "description": "List running isolated hapsim instances.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{}}},
		{"name": "quit", "description": "Stop a running hapsim instance.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}}}},
		{"name": "tap", "description": "Tap (x,y) or visible text.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}, "x": map[string]any{"type": "number"}, "y": map[string]any{"type": "number"}, "text": map[string]any{"type": "string"}}}},
		{"name": "type", "description": "Type text into the focused input field.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}, "text": map[string]any{"type": "string"}}, "required": []string{"text"}}},
		{"name": "key", "description": "Send a system key event.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}, "name": map[string]any{"type": "string"}, "count": map[string]any{"type": "integer"}}, "required": []string{"name"}}},
		{"name": "swipe", "description": "Swipe from (x1,y1) to (x2,y2).", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}, "x1": map[string]any{"type": "number"}, "y1": map[string]any{"type": "number"}, "x2": map[string]any{"type": "number"}, "y2": map[string]any{"type": "number"}, "ms": map[string]any{"type": "integer"}}, "required": []string{"x1", "y1", "x2", "y2"}}},
		{"name": "back", "description": "Press Back.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}}}},
		{"name": "nodes", "description": "Return interactive UI nodes.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}}}},
		{"name": "inspect", "description": "Return full UI tree.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}, "format": map[string]any{"type": "string"}}}},
		{"name": "screenshot", "description": "Capture current screen PNG.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}, "save": map[string]any{"type": "string"}}}},
		{"name": "logs", "description": "Read recent runtime logs.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}, "lines": map[string]any{"type": "integer"}}}},
		{"name": "device", "description": "Change appearance, rotate, device, or home.", "inputSchema": map[string]any{"type": "object", "properties": map[string]any{"instance": map[string]any{"type": "string"}, "setting": map[string]any{"type": "string"}, "value": map[string]any{"type": "string"}}, "required": []string{"setting"}}},
	}
}

func (m *MCPServer) callTool(name string, args map[string]any) map[string]any {
	errResp := func(err error) map[string]any {
		return map[string]any{
			"content": []map[string]any{{"type": "text", "text": "error: " + err.Error()}},
			"isError": true,
		}
	}
	textResp := func(txt string) map[string]any {
		return map[string]any{
			"content": []map[string]any{{"type": "text", "text": txt}},
		}
	}
	getStr := func(k string) string {
		s, _ := args[k].(string)
		return s
	}
	getNum := func(k string) (float64, bool) {
		f, ok := args[k].(float64)
		return f, ok
	}

	switch name {
	case "instances":
		m.mu.Lock()
		var rows []string
		for k, inst := range m.instances {
			st := inst.Status()
			rows = append(rows, fmt.Sprintf("%s: pid=%d port=%d alive=%v backend=%s hap=%s", k, st.PID, st.ControlPort, st.Alive, st.Backend, filepath.Base(st.Target)))
		}
		m.mu.Unlock()
		if len(rows) == 0 {
			return textResp("no running instances")
		}
		return textResp(strings.Join(rows, "\n"))

	case "launch":
		m.mu.Lock()
		active := len(m.instances)
		m.mu.Unlock()
		if active >= m.MaxInstances {
			return errResp(fmt.Errorf("instance limit reached (--max %d); quit one first", m.MaxInstances))
		}
		hapPath, err := m.validatePath(getStr("hap"))
		if err != nil {
			return errResp(err)
		}
		fresh := true
		if b, ok := args["fresh"].(bool); ok {
			fresh = b
		}
		winFlag, _ := args["window"].(bool)
		headless := !(winFlag && m.AllowWindow)
		inst, err := m.Mgr.Launch(manager.LaunchConfig{
			Target:      hapPath,
			Device:      getStr("device"),
			Engine:      getStr("engine"),
			Appearance:  getStr("appearance"),
			Headless:    headless,
			ControlPort: 0,
			Slot:        fmt.Sprintf("mcp-%d", time.Now().UnixNano()%100000),
			Fresh:       fresh,
			Quiet:       true,
		})
		if err != nil {
			return errResp(err)
		}
		if err := WaitControlReady(inst.ControlPort, inst.ControlUnix, inst.Done(), 45*time.Second); err != nil {
			inst.Stop(true)
			return errResp(err)
		}
		m.mu.Lock()
		m.instances[inst.ID] = inst
		m.mu.Unlock()
		reps, _ := SendCommands([]string{"info", "nodes"}, inst.ControlPort, inst.ControlUnix, "127.0.0.1", "", 15*time.Second)
		info, nodes := "", ""
		if len(reps) > 0 {
			info = reps[0].Reply
		}
		if len(reps) > 1 {
			nodes = reps[1].Reply
		}
		return textResp(fmt.Sprintf("launched %s\ninfo: %s\nnodes: %s", inst.ID, info, nodes))

	case "quit":
		inst, err := m.pickInstance(getStr("instance"))
		if err != nil {
			return errResp(err)
		}
		inst.Stop(false)
		m.mu.Lock()
		delete(m.instances, inst.ID)
		m.mu.Unlock()
		return textResp("quit " + inst.ID + ": ok")
	}

	inst, err := m.pickInstance(getStr("instance"))
	if err != nil {
		return errResp(err)
	}
	ctl := func(cmd string) (string, error) {
		reps, err := SendCommands([]string{cmd}, inst.ControlPort, inst.ControlUnix, "127.0.0.1", "", 20*time.Second)
		if err != nil {
			return "", err
		}
		if len(reps) == 0 {
			return "", nil
		}
		return reps[0].Reply, nil
	}

	switch name {
	case "tap":
		var rep string
		if txt := getStr("text"); txt != "" {
			rep, err = ctl("tap-text " + txt)
		} else {
			x, xok := getNum("x")
			y, yok := getNum("y")
			if !xok || !yok {
				return errResp(errors.New("provide `text` or both `x` and `y`"))
			}
			rep, err = ctl(fmt.Sprintf("tap %.1f %.1f", x, y))
		}
		if err != nil {
			return errResp(err)
		}
		nodes, _ := ctl("nodes")
		return textResp(rep + "\n" + nodes)
	case "type":
		rep, err := ctl("text " + getStr("text"))
		if err != nil {
			return errResp(err)
		}
		return textResp(rep)
	case "key":
		cnt := 1
		if c, ok := getNum("count"); ok && c >= 1 {
			cnt = int(c)
		}
		rep, err := ctl(fmt.Sprintf("key %s %d", getStr("name"), cnt))
		if err != nil {
			return errResp(err)
		}
		return textResp(rep)
	case "swipe":
		x1, _ := getNum("x1")
		y1, _ := getNum("y1")
		x2, _ := getNum("x2")
		y2, _ := getNum("y2")
		ms := 240
		if v, ok := getNum("ms"); ok && v > 0 {
			ms = int(v)
		}
		rep, err := ctl(fmt.Sprintf("swipe %.1f %.1f %.1f %.1f %d", x1, y1, x2, y2, ms))
		if err != nil {
			return errResp(err)
		}
		return textResp(rep)
	case "back":
		rep, err := ctl("back")
		if err != nil {
			return errResp(err)
		}
		return textResp(rep)
	case "nodes":
		rep, err := ctl("nodes")
		if err != nil {
			return errResp(err)
		}
		return textResp(rep)
	case "inspect":
		cmd := "tree"
		if getStr("format") == "json" {
			cmd = "tree json"
		}
		rep, err := ctl(cmd)
		if err != nil {
			return errResp(err)
		}
		return textResp(rep)
	case "logs":
		lines := 50
		if n, ok := getNum("lines"); ok && n > 0 {
			lines = int(n)
		}
		tail := inst.LogBus.Tail(lines)
		if len(tail) > 0 {
			return textResp(strings.Join(tail, "\n"))
		}
		rep, err := ctl(fmt.Sprintf("logs %d", lines))
		if err != nil {
			return errResp(err)
		}
		return textResp(rep)
	case "device":
		cmd := strings.TrimSpace(getStr("setting") + " " + getStr("value"))
		rep, err := ctl(cmd)
		if err != nil {
			return errResp(err)
		}
		return textResp(rep)
	case "screenshot":
		save := getStr("save")
		var outPath string
		if save != "" {
			if !validSaveNameRe.MatchString(save) {
				return errResp(errors.New("invalid filename for `save`"))
			}
			outPath = filepath.Join(m.OutDir, save)
		} else {
			f, ferr := os.CreateTemp(m.OutDir, "hapsim-mcp-*.png")
			if ferr != nil {
				return errResp(ferr)
			}
			outPath = f.Name()
			_ = f.Close()
			defer os.Remove(outPath)
		}
		rep, err := ctl("shot " + outPath)
		if err != nil {
			return errResp(err)
		}
		if strings.HasPrefix(rep, "error:") {
			return errResp(errors.New(rep))
		}
		raw, err := os.ReadFile(outPath)
		if err != nil {
			return errResp(err)
		}
		return map[string]any{
			"content": []map[string]any{
				{"type": "text", "text": rep},
				{"type": "image", "data": base64.StdEncoding.EncodeToString(raw), "mimeType": "image/png"},
			},
		}
	default:
		return errResp(fmt.Errorf("unknown tool: %s", name))
	}
}

// HandleRPC processes one JSON-RPC 2.0 request object and returns a response (or nil for notifications).
func (m *MCPServer) HandleRPC(msg map[string]any) map[string]any {
	reqID, hasID := msg["id"]
	if !hasID || reqID == nil {
		return nil
	}
	method, _ := msg["method"].(string)
	params, _ := msg["params"].(map[string]any)
	if params == nil {
		params = map[string]any{}
	}

	switch method {
	case "initialize":
		ver, _ := params["protocolVersion"].(string)
		if ver != mcpLegacyProto && ver != "2025-06-18" {
			ver = mcpLegacyProto
		}
		return map[string]any{
			"jsonrpc": "2.0",
			"id":      reqID,
			"result": map[string]any{
				"protocolVersion": ver,
				"capabilities":    map[string]any{"tools": map[string]any{}},
				"serverInfo":      mcpServerInfo,
			},
		}
	case "server/discover":
		return map[string]any{
			"jsonrpc": "2.0",
			"id":      reqID,
			"result": map[string]any{
				"protocolVersion": mcpModernProto,
				"serverInfo":      mcpServerInfo,
				"capabilities":    map[string]any{"tools": map[string]any{}},
			},
		}
	case "ping":
		return map[string]any{"jsonrpc": "2.0", "id": reqID, "result": map[string]any{}}
	case "tools/list":
		return map[string]any{"jsonrpc": "2.0", "id": reqID, "result": map[string]any{"tools": mcpToolsSchema()}}
	case "tools/call":
		tname, _ := params["name"].(string)
		targs, _ := params["arguments"].(map[string]any)
		if targs == nil {
			targs = map[string]any{}
		}
		return map[string]any{"jsonrpc": "2.0", "id": reqID, "result": m.callTool(tname, targs)}
	default:
		return map[string]any{
			"jsonrpc": "2.0",
			"id":      reqID,
			"error":   map[string]any{"code": -32601, "message": "Method not found: " + method},
		}
	}
}

// ServeStdio serves newline-delimited JSON-RPC 2.0 over in/out streams.
func (m *MCPServer) ServeStdio(in io.Reader, out io.Writer) error {
	defer m.CleanupAll()
	sc := bufio.NewScanner(in)
	sc.Buffer(make([]byte, 0, 64*1024), 4*1024*1024)
	enc := json.NewEncoder(out)
	for sc.Scan() {
		line := strings.TrimSpace(sc.Text())
		if line == "" {
			continue
		}
		var msg map[string]any
		if err := json.Unmarshal([]byte(line), &msg); err != nil {
			_ = enc.Encode(map[string]any{
				"jsonrpc": "2.0",
				"id":      nil,
				"error":   map[string]any{"code": -32700, "message": err.Error()},
			})
			continue
		}
		if resp := m.HandleRPC(msg); resp != nil {
			_ = enc.Encode(resp)
		}
	}
	return sc.Err()
}
