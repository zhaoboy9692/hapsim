package engine

import (
	"bytes"
	"encoding/json"
	"fmt"
	"net"
	"os"
	"os/exec"
	"regexp"
	goruntime "runtime"
	"strconv"
	"strings"
	"sync"
	"time"
)

// OHOS key codes calibrated against OpenHarmony ArkUI libace_compatible.dylib.
var ohosKeyCodes = map[string]int{
	"BACK": 2, "ESC": 2, "ESCAPE": 2, "HOME": 1,
	"DPAD_UP": 2012, "UP": 2012, "DPAD_DOWN": 2013, "DOWN": 2013,
	"DPAD_LEFT": 2014, "LEFT": 2014, "DPAD_RIGHT": 2015, "RIGHT": 2015,
	"TAB": 2049, "SPACE": 2050, "ENTER": 2054, "RETURN": 2054,
	"DEL": 2071, "BACKSPACE": 2071, "BKSP": 2071,
	"FORWARD_DEL": 2055, "DELETE": 2055, "FWD_DEL": 2055,
	"PAGE_UP": 2068, "PAGE_DOWN": 2069, "MOVE_HOME": 2081, "MOVE_END": 2082,
}

type asciiKeySpec struct {
	code  int
	shift bool
}

var asciiToOhosKey map[rune]asciiKeySpec

func init() {
	for d := 0; d <= 9; d++ {
		ohosKeyCodes[strconv.Itoa(d)] = 2000 + d
	}
	for i := 0; i < 26; i++ {
		ohosKeyCodes[string(rune('A'+i))] = 2017 + i
	}
	asciiToOhosKey = map[rune]asciiKeySpec{
		' ': {2050, false}, '\t': {2049, false}, '\n': {2054, false}, '\r': {2054, false},
		',': {2043, false}, '<': {2043, true}, '.': {2044, false}, '>': {2044, true},
		'`': {2056, false}, '~': {2056, true}, '-': {2057, false}, '_': {2057, true},
		'=': {2058, false}, '+': {2058, true}, '[': {2059, false}, '{': {2059, true},
		']': {2060, false}, '}': {2060, true}, '\\': {2061, false}, '|': {2061, true},
		';': {2062, false}, ':': {2062, true}, '\'': {2063, false}, '"': {2063, true},
		'/': {2064, false}, '?': {2064, true},
		')': {2000, true}, '!': {2001, true}, '@': {2002, true}, '#': {2003, true},
		'$': {2004, true}, '%': {2005, true}, '^': {2006, true}, '&': {2007, true},
		'*': {2008, true}, '(': {2009, true},
	}
	for d := 0; d <= 9; d++ {
		asciiToOhosKey[rune('0'+d)] = asciiKeySpec{2000 + d, false}
	}
	for i := 0; i < 26; i++ {
		asciiToOhosKey[rune('a'+i)] = asciiKeySpec{2017 + i, false}
		asciiToOhosKey[rune('A'+i)] = asciiKeySpec{2017 + i, true}
	}
}

const (
	ohosKeyAltLeft   = 2045
	ohosKeyShiftLeft = 2047
	ohosKeyCtrlLeft  = 2072
	ohosKeyMetaLeft  = 2076
	ohosKeyV         = 2038

	modShift = 1
	modAlt   = 2
	modCtrl  = 4
	modMeta  = 8
)

// CommandPipeServer hosts /tmp/<socketName>_commandPipe (NUL-delimited JSON) for Previewer.
type CommandPipeServer struct {
	socketName string
	pipePath   string
	ln         net.Listener

	connMu    sync.Mutex
	conn      net.Conn
	connected chan struct{}
	connOnce  sync.Once

	msgMu    sync.Mutex
	msgCond  *sync.Cond
	messages []map[string]any

	stopOnce sync.Once
	stopCh   chan struct{}
}

func NewCommandPipeServer(socketName string) (*CommandPipeServer, error) {
	p := fmt.Sprintf("/tmp/%s_commandPipe", socketName)
	_ = os.Remove(p)
	ln, err := net.Listen("unix", p)
	if err != nil {
		return nil, err
	}
	s := &CommandPipeServer{
		socketName: socketName,
		pipePath:   p,
		ln:         ln,
		connected:  make(chan struct{}),
		stopCh:     make(chan struct{}),
	}
	s.msgCond = sync.NewCond(&s.msgMu)
	go s.acceptLoop()
	return s, nil
}

func (s *CommandPipeServer) acceptLoop() {
	for {
		c, err := s.ln.Accept()
		if err != nil {
			select {
			case <-s.stopCh:
				return
			default:
				continue
			}
		}
		s.connMu.Lock()
		if s.conn != nil {
			_ = s.conn.Close()
		}
		s.conn = c
		s.connMu.Unlock()
		s.connOnce.Do(func() { close(s.connected) })
		go s.readLoop(c)
	}
}

func (s *CommandPipeServer) readLoop(c net.Conn) {
	defer c.Close()
	var buf bytes.Buffer
	tmp := make([]byte, 64*1024)
	for {
		_ = c.SetReadDeadline(time.Now().Add(400 * time.Millisecond))
		n, err := c.Read(tmp)
		if n > 0 {
			buf.Write(tmp[:n])
			for {
				data := buf.Bytes()
				idx := bytes.IndexByte(data, 0)
				if idx < 0 {
					break
				}
				raw := append([]byte(nil), data[:idx]...)
				buf.Next(idx + 1)
				if len(raw) == 0 {
					continue
				}
				var obj map[string]any
				if json.Unmarshal(raw, &obj) != nil {
					obj = map[string]any{"_raw": string(raw)}
				}
				s.msgMu.Lock()
				s.messages = append(s.messages, obj)
				if len(s.messages) > 512 {
					s.messages = s.messages[len(s.messages)-256:]
				}
				s.msgCond.Broadcast()
				s.msgMu.Unlock()
			}
		}
		if err != nil {
			select {
			case <-s.stopCh:
				return
			default:
			}
			if ne, ok := err.(net.Error); ok && ne.Timeout() {
				continue
			}
			return
		}
	}
}

// Send writes a NUL-delimited Previewer command and optionally waits for the matching reply.
func (s *CommandPipeServer) Send(command, cmdType string, args map[string]any, waitReply bool, timeout time.Duration) map[string]any {
	if s == nil {
		return nil
	}
	select {
	case <-s.connected:
	case <-s.stopCh:
		return nil
	case <-time.After(10 * time.Second):
		return nil
	}
	payload := map[string]any{
		"version": "1.0.1",
		"command": command,
		"type":    cmdType,
	}
	if args != nil {
		payload["args"] = args
	}
	raw, err := json.Marshal(payload)
	if err != nil {
		return nil
	}
	wire := append(raw, 0)

	s.msgMu.Lock()
	startIdx := len(s.messages)
	s.msgMu.Unlock()

	s.connMu.Lock()
	c := s.conn
	if c != nil {
		_ = c.SetWriteDeadline(time.Now().Add(2 * time.Second))
		_, err = c.Write(wire)
	}
	s.connMu.Unlock()
	if c == nil || err != nil || !waitReply {
		return nil
	}

	if timeout <= 0 {
		timeout = 3 * time.Second
	}
	deadline := time.Now().Add(timeout)
	doneTimer := time.AfterFunc(timeout, func() {
		s.msgMu.Lock()
		s.msgCond.Broadcast()
		s.msgMu.Unlock()
	})
	defer doneTimer.Stop()

	s.msgMu.Lock()
	defer s.msgMu.Unlock()
	for time.Now().Before(deadline) {
		select {
		case <-s.stopCh:
			return nil
		default:
		}
		if startIdx > len(s.messages) {
			startIdx = 0
		}
		for i := startIdx; i < len(s.messages); i++ {
			if cmdName, _ := s.messages[i]["command"].(string); cmdName == command {
				return s.messages[i]
			}
		}
		s.msgCond.Wait()
	}
	return nil
}

func (s *CommandPipeServer) SendKeyPair(code int, pressed []int, keyStr string, waitReply bool) {
	if s == nil || code < 2000 || code > 2119 {
		return
	}
	pc := make([]int, 0, len(pressed))
	for _, c := range pressed {
		if c >= 2000 && c <= 2119 {
			pc = append(pc, c)
		}
	}
	if len(pc) == 0 {
		pc = []int{code}
	}
	for _, act := range []int{0, 1} {
		s.Send("KeyPress", "action", map[string]any{
			"isInputMethod": false,
			"keyCode":       code,
			"keyAction":     act,
			"pressedCodes":  pc,
			"keyString":     keyStr,
		}, waitReply, 2*time.Second)
	}
}

func (s *CommandPipeServer) PasteViaClipboard(text string) {
	if s == nil || text == "" || goruntime.GOOS != "darwin" {
		return
	}
	prev, prevErr := exec.Command("pbpaste").Output()
	cp := exec.Command("pbcopy")
	cp.Stdin = strings.NewReader(text)
	if err := cp.Run(); err == nil {
		s.SendKeyPair(ohosKeyV, []int{ohosKeyMetaLeft, ohosKeyV}, "v", true)
		time.Sleep(80 * time.Millisecond)
	}
	if prevErr == nil {
		rest := exec.Command("pbcopy")
		rest.Stdin = bytes.NewReader(prev)
		_ = rest.Run()
	}
}

func (s *CommandPipeServer) DispatchKey(keyName string, modifiers int, waitReply bool) {
	raw := strings.TrimSpace(keyName)
	if raw == "" || s == nil {
		return
	}
	kn := strings.ToUpper(raw)
	mods := modifiers

	if strings.Contains(kn, "+") && len(kn) > 1 {
		parts := strings.Split(kn, "+")
		kn = strings.TrimSpace(parts[len(parts)-1])
		for _, p := range parts[:len(parts)-1] {
			switch strings.TrimSpace(p) {
			case "SHIFT":
				mods |= modShift
			case "ALT", "OPT", "OPTION":
				mods |= modAlt
			case "CTRL", "CONTROL":
				mods |= modCtrl
			case "CMD", "COMMAND", "META", "SUPER":
				mods |= modMeta
			}
		}
	}

	if (kn == "BACK" || kn == "ESC" || kn == "ESCAPE" || kn == "2") && mods == 0 {
		s.Send("BackClicked", "action", map[string]any{}, true, 2*time.Second)
		return
	}
	if kn == "PASTE" {
		s.SendKeyPair(ohosKeyV, []int{ohosKeyMetaLeft, ohosKeyV}, "v", waitReply)
		return
	}

	code := 0
	if n, err := strconv.Atoi(kn); err == nil {
		code = n
	} else {
		code = ohosKeyCodes[kn]
	}
	if code <= 0 && len([]rune(raw)) == 1 && mods == 0 {
		s.DispatchText(raw)
		return
	}
	if code <= 0 {
		return
	}

	var pressed []int
	if mods&modShift != 0 {
		pressed = append(pressed, ohosKeyShiftLeft)
	}
	if mods&modAlt != 0 {
		pressed = append(pressed, ohosKeyAltLeft)
	}
	if mods&modCtrl != 0 {
		pressed = append(pressed, ohosKeyCtrlLeft)
	}
	if mods&modMeta != 0 {
		pressed = append(pressed, ohosKeyMetaLeft)
	}
	pressed = append(pressed, code)
	s.SendKeyPair(code, pressed, raw, waitReply)
}

func (s *CommandPipeServer) DispatchText(text string) {
	if s == nil || text == "" {
		return
	}
	var nonASCII strings.Builder
	flushNonASCII := func() {
		if nonASCII.Len() > 0 {
			s.PasteViaClipboard(nonASCII.String())
			nonASCII.Reset()
		}
	}
	for _, ch := range text {
		if spec, ok := asciiToOhosKey[ch]; ok {
			flushNonASCII()
			pressed := []int{spec.code}
			if spec.shift {
				pressed = []int{ohosKeyShiftLeft, spec.code}
			}
			s.SendKeyPair(spec.code, pressed, string(ch), false)
		} else if ch >= 0x80 {
			nonASCII.WriteRune(ch)
		}
	}
	flushNonASCII()
}

func (s *CommandPipeServer) Close() {
	if s == nil {
		return
	}
	s.stopOnce.Do(func() {
		close(s.stopCh)
		s.msgMu.Lock()
		s.msgCond.Broadcast()
		s.msgMu.Unlock()
		s.connMu.Lock()
		if s.conn != nil {
			_ = s.conn.Close()
			s.conn = nil
		}
		s.connMu.Unlock()
		if s.ln != nil {
			_ = s.ln.Close()
		}
		_ = os.Remove(s.pipePath)
	})
}

// --- ArkUI Inspector JSON -> UiNode formatting ---

type UiNode struct {
	ID        string   `json:"id"`
	Role      string   `json:"role"`
	Bounds    [4]int   `json:"bounds"`
	Text      string   `json:"text"`
	Desc      string   `json:"desc"`
	Hint      string   `json:"hint"`
	ResID     string   `json:"resId"`
	Clickable bool     `json:"clickable"`
	Field     bool     `json:"field"`
	Focused   bool     `json:"focused"`
	Enabled   bool     `json:"enabled"`
	Visible   bool     `json:"visible"`
	Children  []UiNode `json:"children"`
}

func (n UiNode) Center() (int, int) {
	return (n.Bounds[0] + n.Bounds[2]) / 2, (n.Bounds[1] + n.Bounds[3]) / 2
}

var numRe = regexp.MustCompile(`-?\d+(?:\.\d+)?`)

var clickableRoles = map[string]bool{
	"Button": true, "Toggle": true, "Checkbox": true, "Radio": true, "TabContent": true,
	"TabBar": true, "ListItem": true, "GridItem": true, "MenuItem": true, "Hyperlink": true,
	"Slider": true, "Switch": true, "Select": true, "StepperItem": true, "Counter": true,
	"Rating": true, "Navigation": true,
}

var fieldRoles = map[string]bool{
	"TextInput": true, "TextArea": true, "Search": true, "RichEditor": true,
}

func parseArkUIRect(rectStr string) [4]int {
	if rectStr == "" {
		return [4]int{}
	}
	ms := numRe.FindAllString(rectStr, 4)
	if len(ms) < 4 {
		return [4]int{}
	}
	var v [4]float64
	for i := 0; i < 4; i++ {
		v[i], _ = strconv.ParseFloat(ms[i], 64)
	}
	if strings.Contains(rectStr, "[") {
		return [4]int{int(v[0] + 0.5), int(v[1] + 0.5), int(v[2] + 0.5), int(v[3] + 0.5)}
	}
	return [4]int{int(v[0] + 0.5), int(v[1] + 0.5), int(v[0] + v[2] + 0.5), int(v[1] + v[3] + 0.5)}
}

func ParseInspectorTree(raw any, vpW, vpH int) []UiNode {
	if s, ok := raw.(string); ok {
		var parsed any
		if json.Unmarshal([]byte(s), &parsed) != nil {
			return nil
		}
		raw = parsed
	}
	counter := 0
	var conv func(obj map[string]any) UiNode
	conv = func(obj map[string]any) UiNode {
		idx := counter
		counter++
		role, _ := obj["$type"].(string)
		if role == "" {
			role, _ = obj["type"].(string)
		}
		if role == "" {
			role = "Component"
		}
		attrs, _ := obj["$attrs"].(map[string]any)
		if attrs == nil {
			attrs = map[string]any{}
		}
		rectStr, _ := obj["$rect"].(string)
		if rectStr == "" {
			rectStr, _ = attrs["rect"].(string)
		}
		bounds := parseArkUIRect(rectStr)
		if bounds == ([4]int{}) && idx == 0 {
			bounds = [4]int{0, 0, vpW, vpH}
		}
		resID, _ := attrs["id"].(string)
		text := ""
		for _, k := range []string{"content", "label", "text", "value"} {
			if val, ok := attrs[k]; ok && val != nil {
				sv := fmt.Sprintf("%v", val)
				if sv != "" {
					text = sv
					break
				}
			}
		}
		hint, _ := attrs["placeholder"].(string)
		desc, _ := attrs["accessibilityText"].(string)
		if desc == "" {
			desc, _ = attrs["accessibilityDescription"].(string)
		}
		vis := strings.ToLower(fmt.Sprintf("%v", attrs["visibility"]))
		visible := vis != "visibility.none" && vis != "visibility.hidden" && vis != "none" && vis != "hidden"
		enabled := strings.ToLower(fmt.Sprintf("%v", attrs["enabled"])) != "false"
		clickable := clickableRoles[role] || strings.EqualFold(fmt.Sprintf("%v", attrs["clickable"]), "true") || attrs["onClick"] != nil
		focused := strings.EqualFold(fmt.Sprintf("%v", attrs["focused"]), "true")

		nid := fmt.Sprintf("p%d", idx)
		if idv, ok := obj["$ID"]; ok && idv != nil {
			nid = fmt.Sprintf("p%v", idv)
		}
		var children []UiNode
		chRaw, _ := obj["$children"].([]any)
		if len(chRaw) == 0 {
			chRaw, _ = obj["children"].([]any)
		}
		for _, ch := range chRaw {
			if cm, ok := ch.(map[string]any); ok {
				children = append(children, conv(cm))
			}
		}
		return UiNode{
			ID:        nid,
			Role:      role,
			Bounds:    bounds,
			Text:      text,
			Desc:      desc,
			Hint:      hint,
			ResID:     resID,
			Clickable: clickable,
			Field:     fieldRoles[role],
			Focused:   focused,
			Enabled:   enabled,
			Visible:   visible,
			Children:  children,
		}
	}

	switch v := raw.(type) {
	case map[string]any:
		return []UiNode{conv(v)}
	case []any:
		var out []UiNode
		for _, item := range v {
			if m, ok := item.(map[string]any); ok {
				out = append(out, conv(m))
			}
		}
		return out
	default:
		return nil
	}
}

func FlattenNodes(roots []UiNode) []UiNode {
	var out []UiNode
	var walk func(n UiNode)
	walk = func(n UiNode) {
		if !n.Visible {
			return
		}
		out = append(out, n)
		for _, c := range n.Children {
			walk(c)
		}
	}
	for _, r := range roots {
		walk(r)
	}
	return out
}

func FormatNodesLine(roots []UiNode) string {
	quote := func(s string) string {
		r := strings.NewReplacer(`\`, `\\`, `"`, `\"`, "\n", `\n`, "\r", `\r`)
		return r.Replace(s)
	}
	var parts []string
	for _, n := range FlattenNodes(roots) {
		if n.Text == "" && n.Desc == "" && n.Hint == "" && !n.Clickable && !n.Field {
			continue
		}
		seg := fmt.Sprintf("[%d,%d,%d,%d]", n.Bounds[0], n.Bounds[1], n.Bounds[2], n.Bounds[3])
		var flags []string
		if n.Field {
			flags = append(flags, "field")
		}
		if n.Clickable {
			flags = append(flags, "clickable")
		}
		if len(flags) > 0 {
			seg += " " + strings.Join(flags, " ")
		}
		var attrs []string
		if n.Text != "" {
			attrs = append(attrs, fmt.Sprintf(`text="%s"`, quote(n.Text)))
		}
		if n.Hint != "" {
			attrs = append(attrs, fmt.Sprintf(`hint="%s"`, quote(n.Hint)))
		}
		if n.Desc != "" {
			attrs = append(attrs, fmt.Sprintf(`desc="%s"`, quote(n.Desc)))
		}
		if n.ResID != "" {
			attrs = append(attrs, fmt.Sprintf(`id="%s"`, quote(n.ResID)))
		}
		if n.Role != "" {
			attrs = append(attrs, fmt.Sprintf(`role="%s"`, quote(n.Role)))
		}
		if len(attrs) > 0 {
			seg += " " + strings.Join(attrs, " ")
		}
		parts = append(parts, seg)
	}
	return strings.Join(parts, "; ")
}

func FormatTreeIndented(roots []UiNode) string {
	var lines []string
	var walk func(n UiNode, depth int)
	walk = func(n UiNode, depth int) {
		label := n.Text
		if label == "" {
			label = n.Desc
		}
		if label == "" {
			label = n.Hint
		}
		seg := fmt.Sprintf("%s%s %s", strings.Repeat("  ", depth), n.ID, n.Role)
		if n.ResID != "" {
			seg += " #" + n.ResID
		}
		if label != "" {
			seg += fmt.Sprintf(` "%s"`, label)
		}
		seg += fmt.Sprintf(" [%d,%d,%d,%d]", n.Bounds[0], n.Bounds[1], n.Bounds[2], n.Bounds[3])
		var flags []string
		if n.Clickable {
			flags = append(flags, "clickable")
		}
		if n.Field {
			flags = append(flags, "field")
		}
		if n.Focused {
			flags = append(flags, "focused")
		}
		if len(flags) > 0 {
			seg += " " + strings.Join(flags, ",")
		}
		lines = append(lines, seg)
		for _, c := range n.Children {
			walk(c, depth+1)
		}
	}
	for _, r := range roots {
		walk(r, 0)
	}
	return strings.Join(lines, "\n")
}
