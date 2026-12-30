package control

import (
	"bufio"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"

	hr "hapsim/internal/runtime"
)

// LiveInstance describes a running hapsim instance discovered in work/tmp/<pid>.
type LiveInstance struct {
	PID      int    `json:"pid"`
	Port     int    `json:"port"`
	Bundle   string `json:"bundle"`
	Device   string `json:"device"`
	Owner    string `json:"owner"`
	UnixSock string `json:"unixSock,omitempty"`
}

// ListInstances scans stateDir/tmp/<pid> for live running instances.
func ListInstances(stateDir string) []LiveInstance {
	if stateDir == "" {
		stateDir = hr.StateDir("")
	}
	tmpRoot := filepath.Join(stateDir, "tmp")
	entries, err := os.ReadDir(tmpRoot)
	if err != nil {
		return nil
	}
	var out []LiveInstance
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		pidStr := e.Name()
		if dash := strings.IndexByte(pidStr, '-'); dash > 0 {
			pidStr = pidStr[:dash]
		}
		pid, err := strconv.Atoi(pidStr)
		if err != nil || pid <= 0 {
			continue
		}
		if err := syscall.Kill(pid, 0); err != nil && err != syscall.EPERM {
			continue
		}
		dir := filepath.Join(tmpRoot, e.Name())
		portRaw, perr := os.ReadFile(filepath.Join(dir, "control.port"))
		sockRaw, serr := os.ReadFile(filepath.Join(dir, "control.sock"))
		if perr != nil && serr != nil {
			continue
		}
		port := 0
		if perr == nil {
			port, _ = strconv.Atoi(strings.TrimSpace(string(portRaw)))
		}
		usock := ""
		if serr == nil {
			usock = strings.TrimSpace(string(sockRaw))
		}
		bundle, device, owner := "?", "phone", ""
		if infoRaw, err := os.ReadFile(filepath.Join(dir, "launch.info")); err == nil {
			for _, line := range strings.Split(string(infoRaw), "\n") {
				k, v, ok := strings.Cut(line, "=")
				if !ok {
					continue
				}
				switch strings.TrimSpace(k) {
				case "bundle":
					bundle = strings.TrimSpace(v)
				case "hap":
					if bundle == "?" {
						bundle = filepath.Base(strings.TrimSpace(v))
					}
				case "device":
					device = strings.TrimSpace(v)
				case "owner":
					owner = strings.TrimSpace(v)
				}
			}
		}
		out = append(out, LiveInstance{
			PID:      pid,
			Port:     port,
			Bundle:   bundle,
			Device:   device,
			Owner:    owner,
			UnixSock: usock,
		})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].PID < out[j].PID })
	return out
}

// CmdReply pairs a sent command with its single-line response.
type CmdReply struct {
	Command string
	Reply   string
}

// SendCommands executes one or more line-oriented commands against a control TCP port or Unix socket.
func SendCommands(cmds []string, port int, unixPath, host, leaseID string, timeout time.Duration) ([]CmdReply, error) {
	if host == "" {
		host = "127.0.0.1"
	}
	if timeout <= 0 {
		timeout = 30 * time.Second
	}
	var conn net.Conn
	var err error
	if unixPath != "" {
		conn, err = net.DialTimeout("unix", unixPath, 5*time.Second)
	} else if port > 0 {
		conn, err = net.DialTimeout("tcp", fmt.Sprintf("%s:%d", host, port), 5*time.Second)
	} else {
		return nil, errors.New("either port or unixPath must be specified")
	}
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(timeout))

	br := bufio.NewReader(conn)
	if leaseID != "" {
		if _, err := conn.Write([]byte("claim use " + leaseID + "\n")); err != nil {
			return nil, err
		}
		rep, err := br.ReadString('\n')
		if err != nil {
			return nil, err
		}
		if strings.TrimSpace(rep) != "ok" {
			return nil, errors.New(strings.TrimSpace(rep))
		}
	}

	results := make([]CmdReply, 0, len(cmds))
	for _, cmd := range cmds {
		words := strings.Fields(cmd)
		if len(words) >= 2 && words[0] == "wait" {
			if ms, err := strconv.Atoi(words[1]); err == nil && ms >= 0 {
				time.Sleep(time.Duration(ms) * time.Millisecond)
				continue
			}
		}
		_ = conn.SetDeadline(time.Now().Add(timeout))
		if _, err := conn.Write([]byte(cmd + "\n")); err != nil {
			return results, err
		}
		rep, err := br.ReadString('\n')
		if err != nil {
			return results, err
		}
		results = append(results, CmdReply{
			Command: cmd,
			Reply:   strings.TrimSpace(rep),
		})
	}
	return results, nil
}

// WaitControlReady polls `ping` until it receives `pong` or timeout/process-exit fires.
func WaitControlReady(port int, unixPath string, done <-chan struct{}, timeout time.Duration) error {
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if done != nil {
			select {
			case <-done:
				return errors.New("instance exited before control port became ready")
			default:
			}
		}
		reps, err := SendCommands([]string{"ping"}, port, unixPath, "127.0.0.1", "", 1500*time.Millisecond)
		if err == nil && len(reps) > 0 && reps[0].Reply == "pong" {
			return nil
		}
		time.Sleep(100 * time.Millisecond)
	}
	return fmt.Errorf("timed out after %v waiting for control endpoint", timeout)
}

// RunCtlCLI executes `hapsim ctl ...` subcommands with full parity with host/ctl.py.
func RunCtlCLI(args []string, stateDir string) int {
	if stateDir == "" {
		stateDir = hr.StateDir("")
	}
	if len(args) == 0 || args[0] == "-h" || args[0] == "--help" {
		fmt.Println("Usage: hapsim ctl [list | apps | container BUNDLE | erase BUNDLE | --unix PATH CMD | PORT|@SEL CMD...]")
		return 0
	}
	if args[0] == "apps" || args[0] == "container" || args[0] == "erase" {
		return runDataCommand(args, stateDir)
	}
	live := ListInstances(stateDir)
	if args[0] == "list" {
		for _, inst := range live {
			ep := fmt.Sprintf("unix:%s", inst.UnixSock)
			if inst.Port > 0 {
				ep = fmt.Sprintf("port %-6d", inst.Port)
			}
			line := fmt.Sprintf("%7d  %s  %-9s %s", inst.PID, ep, inst.Device, inst.Bundle)
			if inst.Owner != "" {
				line += fmt.Sprintf("  [%s]", inst.Owner)
			}
			fmt.Println(line)
		}
		return 0
	}

	var port int
	var unixPath string
	rest := args

	if rest[0] == "--unix" {
		if len(rest) < 3 {
			fmt.Fprintln(os.Stderr, "usage: hapsim ctl --unix PATH CMD [ARG...]")
			return 2
		}
		unixPath = rest[1]
		rest = rest[2:]
	} else if p, err := strconv.Atoi(rest[0]); err == nil && p > 0 {
		port = p
		rest = rest[1:]
	} else {
		sel := ""
		if strings.HasPrefix(rest[0], "@") {
			sel = rest[0][1:]
			rest = rest[1:]
		}
		var matched []LiveInstance
		for _, inst := range live {
			if sel == "" || sel == strconv.Itoa(inst.PID) || sel == strconv.Itoa(inst.Port) || strings.Contains(inst.Bundle, sel) {
				matched = append(matched, inst)
			}
		}
		if len(matched) != 1 {
			fmt.Fprintf(os.Stderr, "%d instances match; use `hapsim ctl list` and pass PORT or @PID\n", len(matched))
			return 2
		}
		port = matched[0].Port
		if port == 0 {
			unixPath = matched[0].UnixSock
		}
	}

	leaseID := ""
	if len(rest) >= 3 && rest[0] == "--lease" {
		leaseID = rest[1]
		rest = rest[2:]
	}
	if len(rest) == 0 {
		fmt.Fprintln(os.Stderr, "error: missing control command")
		return 2
	}

	rawParts := strings.Split(strings.Join(rest, " "), ";")
	cmds := make([]string, 0, len(rawParts))
	for _, p := range rawParts {
		if t := strings.TrimSpace(p); t != "" {
			cmds = append(cmds, t)
		}
	}
	replies, err := SendCommands(cmds, port, unixPath, "127.0.0.1", leaseID, 30*time.Second)
	if err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	rc := 0
	for _, r := range replies {
		if len(replies) == 1 {
			fmt.Println(r.Reply)
		} else {
			fmt.Printf("%s -> %s\n", redactCmd(r.Command), r.Reply)
		}
		if strings.HasPrefix(r.Reply, "error:") {
			rc = 1
		}
	}
	return rc
}

func runDataCommand(args []string, stateDir string) int {
	dataRoot := filepath.Join(stateDir, "data")
	cmd := args[0]
	if cmd == "apps" {
		entries, err := os.ReadDir(dataRoot)
		if err != nil {
			return 0
		}
		sort.Slice(entries, func(i, j int) bool { return entries[i].Name() < entries[j].Name() })
		for _, e := range entries {
			if !e.IsDir() {
				continue
			}
			slotsDir, _ := os.ReadDir(filepath.Join(dataRoot, e.Name()))
			var slots []string
			for _, s := range slotsDir {
				if s.IsDir() {
					slots = append(slots, s.Name())
				}
			}
			sort.Strings(slots)
			fmt.Printf("%-48s %s\n", e.Name(), strings.Join(slots, ", "))
		}
		return 0
	}
	if len(args) < 2 {
		fmt.Fprintf(os.Stderr, "usage: hapsim ctl %s BUNDLE\n", cmd)
		return 2
	}
	pkgDir := filepath.Join(dataRoot, args[1])
	entries, err := os.ReadDir(pkgDir)
	if err != nil {
		fmt.Fprintf(os.Stderr, "no data for %s\n", args[1])
		return 1
	}
	var slots []string
	for _, e := range entries {
		if e.IsDir() {
			slots = append(slots, filepath.Join(pkgDir, e.Name()))
		}
	}
	sort.Strings(slots)
	if cmd == "container" {
		for _, s := range slots {
			fmt.Println(s)
		}
		return 0
	}
	var busy []string
	for _, s := range slots {
		if slotInUse(s) {
			busy = append(busy, s)
		}
	}
	if len(busy) > 0 {
		fmt.Fprintf(os.Stderr, "in use by a running instance: %s; quit it first\n", strings.Join(busy, ", "))
		return 1
	}
	if err := os.RemoveAll(pkgDir); err != nil {
		fmt.Fprintf(os.Stderr, "error: %v\n", err)
		return 1
	}
	fmt.Printf("erased %s\n", pkgDir)
	return 0
}

func slotInUse(slotDir string) bool {
	lf := filepath.Join(slotDir, ".lock")
	f, err := os.OpenFile(lf, os.O_RDWR, 0o644)
	if err != nil {
		return false
	}
	defer f.Close()
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		return true
	}
	_ = syscall.Flock(int(f.Fd()), syscall.LOCK_UN)
	return false
}

func redactCmd(cmd string) string {
	verb, rest, ok := strings.Cut(strings.TrimSpace(cmd), " ")
	if ok && (strings.EqualFold(verb, "text") || strings.EqualFold(verb, "type")) {
		return fmt.Sprintf("%s (%d chars)", verb, len(strings.TrimSpace(rest)))
	}
	return cmd
}
