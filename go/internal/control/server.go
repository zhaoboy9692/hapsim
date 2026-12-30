package control

import (
	"bufio"
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

var httpMethodPrefixes = []string{
	"GET ", "POST ", "PUT ", "DELETE ", "HEAD ", "OPTIONS ", "PATCH ", "CONNECT ",
}

var readOnlyCmds = map[string]bool{
	"ping": true, "info": true, "shot": true, "tree": true, "nodes": true,
	"viewtree": true, "logs": true, "events": true, "stats": true, "settle": true,
}

// Dispatcher handles a single control command (verb, arg) and returns a single-line reply.
type Dispatcher func(verb, arg string) string

// Server is a concurrent TCP/Unix line-oriented control server compatible with apksim/hapsim ctl.
type Server struct {
	dispatcher Dispatcher
	bindAddr   string
	reqPort    int
	unixPath   string

	tcpLn  net.Listener
	unixLn net.Listener
	port   int

	stopOnce sync.Once
	stopCh   chan struct{}

	leaseMu       sync.Mutex
	leaseID       string
	leaseLastUsed time.Time
	leaseTTL      time.Duration
}

// NewServer constructs a ControlServer. Pass tcpPort < 0 to disable TCP, 0 for ephemeral.
func NewServer(dispatcher Dispatcher, tcpPort int, bindAddr, unixPath string) *Server {
	if bindAddr == "" {
		bindAddr = "127.0.0.1"
	}
	return &Server{
		dispatcher: dispatcher,
		bindAddr:   bindAddr,
		reqPort:    tcpPort,
		unixPath:   unixPath,
		stopCh:     make(chan struct{}),
		leaseTTL:   10 * time.Minute,
	}
}

// Start opens the configured TCP and/or Unix listeners and begins accepting connections.
func (s *Server) Start() (int, string, error) {
	if s.reqPort >= 0 {
		ln, err := net.Listen("tcp", fmt.Sprintf("%s:%d", s.bindAddr, s.reqPort))
		if err != nil {
			return 0, "", err
		}
		s.tcpLn = ln
		s.port = ln.Addr().(*net.TCPAddr).Port
		go s.acceptLoop(ln)
	}
	if s.unixPath != "" {
		abs, err := filepath.Abs(s.unixPath)
		if err != nil {
			s.Stop()
			return 0, "", err
		}
		if err := os.MkdirAll(filepath.Dir(abs), 0o755); err != nil {
			s.Stop()
			return 0, "", err
		}
		_ = os.Remove(abs)
		ln, err := net.Listen("unix", abs)
		if err != nil {
			s.Stop()
			return 0, "", err
		}
		s.unixLn = ln
		s.unixPath = abs
		go s.acceptLoop(ln)
	}
	return s.port, s.unixPath, nil
}

// Port returns the bound TCP port (0 if disabled).
func (s *Server) Port() int { return s.port }

// UnixPath returns the bound Unix socket path ("" if disabled).
func (s *Server) UnixPath() string { return s.unixPath }

func (s *Server) acceptLoop(ln net.Listener) {
	for {
		conn, err := ln.Accept()
		if err != nil {
			select {
			case <-s.stopCh:
				return
			default:
				if ne, ok := err.(net.Error); ok && ne.Timeout() {
					continue
				}
				return
			}
		}
		go s.handleConn(conn)
	}
}

func (s *Server) checkLease(verb, connLease string) string {
	if readOnlyCmds[verb] || verb == "claim" {
		return ""
	}
	s.leaseMu.Lock()
	defer s.leaseMu.Unlock()
	if s.leaseID == "" {
		return ""
	}
	if time.Since(s.leaseLastUsed) > s.leaseTTL {
		s.leaseID = ""
		return ""
	}
	if connLease == s.leaseID {
		s.leaseLastUsed = time.Now()
		return ""
	}
	return "error: write lease held by another client"
}

func (s *Server) handleClaim(arg string, connLease *string) string {
	parts := strings.Fields(arg)
	s.leaseMu.Lock()
	defer s.leaseMu.Unlock()
	now := time.Now()
	if s.leaseID != "" && now.Sub(s.leaseLastUsed) > s.leaseTTL {
		s.leaseID = ""
	}
	if len(parts) == 0 {
		if s.leaseID != "" && *connLease != s.leaseID {
			return "error: write lease held by another client"
		}
		if s.leaseID == "" {
			s.leaseID = randomHex(8)
		}
		s.leaseLastUsed = now
		*connLease = s.leaseID
		return "ok " + s.leaseID
	}
	switch parts[0] {
	case "status":
		if s.leaseID != "" {
			return "leased " + s.leaseID
		}
		return "free"
	case "--force":
		s.leaseID = randomHex(8)
		s.leaseLastUsed = now
		*connLease = s.leaseID
		return "ok " + s.leaseID
	case "use":
		if len(parts) == 2 && s.leaseID != "" && parts[1] == s.leaseID {
			*connLease = parts[1]
			s.leaseLastUsed = now
			return "ok"
		}
		return "error: invalid write lease"
	case "release":
		if s.leaseID == "" || *connLease == s.leaseID {
			s.leaseID = ""
			*connLease = ""
			return "ok"
		}
		return "error: write lease held by another client"
	default:
		return "error: usage: claim [--force|status|use ID|release]"
	}
}

func (s *Server) handleConn(conn net.Conn) {
	defer conn.Close()
	var connLease string
	reader := bufio.NewReaderSize(conn, 16*1024)
	for {
		_ = conn.SetReadDeadline(time.Now().Add(30 * time.Second))
		raw, err := reader.ReadString('\n')
		if err != nil {
			if ne, ok := err.(net.Error); ok && ne.Timeout() {
				select {
				case <-s.stopCh:
					return
				default:
					continue
				}
			}
			return
		}
		line := strings.TrimSpace(raw)
		if line == "" {
			continue
		}
		for _, pfx := range httpMethodPrefixes {
			if strings.HasPrefix(line, pfx) {
				_, _ = conn.Write([]byte("error: HTTP requests are refused on the control port\n"))
				return
			}
		}
		verb, arg, _ := strings.Cut(line, " ")
		verb = strings.ToLower(strings.TrimSpace(verb))
		arg = strings.TrimSpace(arg)

		var reply string
		if verb == "claim" {
			reply = s.handleClaim(arg, &connLease)
		} else if deny := s.checkLease(verb, connLease); deny != "" {
			reply = deny
		} else {
			reply = s.dispatcher(verb, arg)
		}
		safe := strings.ReplaceAll(strings.ReplaceAll(reply, "\r", " "), "\n", "; ")
		_, _ = conn.Write([]byte(safe + "\n"))
		if verb == "quit" && !strings.HasPrefix(reply, "error:") {
			return
		}
	}
}

// Stop closes all listeners and removes any Unix socket file.
func (s *Server) Stop() {
	s.stopOnce.Do(func() {
		close(s.stopCh)
		if s.tcpLn != nil {
			_ = s.tcpLn.Close()
		}
		if s.unixLn != nil {
			_ = s.unixLn.Close()
		}
		if s.unixPath != "" {
			_ = os.Remove(s.unixPath)
		}
	})
}

func randomHex(n int) string {
	b := make([]byte, n)
	_, _ = rand.Read(b)
	return hex.EncodeToString(b)
}
