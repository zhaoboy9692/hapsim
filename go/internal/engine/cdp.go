package engine

import (
	"bytes"
	"crypto/rand"
	"encoding/base64"
	"encoding/binary"
	"fmt"
	"io"
	"net"
	"time"
)

// RunCDPAutoResume connects to Previewer's ArkCompiler CDP WebSocket, immediately skips all
// startup pauses and disables Debugger hooks (4x-24x faster commercial app cold start), and
// keeps the connection alive until stopCh closes so late/Sendable Debugger.paused events resume.
func RunCDPAutoResume(port int, stopCh <-chan struct{}, logf func(string)) {
	deadline := time.Now().Add(25 * time.Second)
	for time.Now().Before(deadline) {
		select {
		case <-stopCh:
			return
		default:
		}
		conn, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", port), 1500*time.Millisecond)
		if err != nil {
			time.Sleep(80 * time.Millisecond)
			continue
		}
		if !wsClientHandshake(conn, port, "") {
			_ = conn.Close()
			time.Sleep(80 * time.Millisecond)
			continue
		}
		initMsgs := []string{
			`{"id":1,"method":"Runtime.enable"}`,
			`{"id":2,"method":"Debugger.enable"}`,
			`{"id":3,"method":"Debugger.setSkipAllPauses","params":{"skip":true}}`,
			`{"id":4,"method":"Runtime.runIfWaitingForDebugger"}`,
			`{"id":5,"method":"Debugger.disable"}`,
		}
		for _, m := range initMsgs {
			_ = writeWSFrame(conn, 0x1, []byte(m))
		}
		if logf != nil {
			logf(fmt.Sprintf("CDP attached on 127.0.0.1:%d -> setSkipAllPauses + runIfWaitingForDebugger + Debugger.disable", port))
		}

		reqID := 6
		for {
			select {
			case <-stopCh:
				_ = conn.Close()
				return
			default:
			}
			opcode, payload, ok := readWSFrame(conn, stopCh)
			if !ok {
				_ = conn.Close()
				return
			}
			switch opcode {
			case 0x8: // close
				_ = conn.Close()
				return
			case 0x9: // ping -> pong
				_ = writeWSFrame(conn, 0xA, payload)
			case 0x1: // text
				if bytes.Contains(payload, []byte("Debugger.paused")) {
					_ = writeWSFrame(conn, 0x1, []byte(fmt.Sprintf(`{"id":%d,"method":"Debugger.resume"}`, reqID)))
					if logf != nil {
						logf(fmt.Sprintf("CDP resumed Debugger.paused (id=%d)", reqID))
					}
					reqID++
				}
			}
		}
	}
}

// RunWSDrainClient connects to Previewer's VirtualScreen WebSocket so VirtualScreenImpl's
// first-frame handshake completes cleanly while actual pixels flow zero-copy over HAPSIM_SHM_PATH.
func RunWSDrainClient(port int, stopCh <-chan struct{}) {
	deadline := time.Now().Add(25 * time.Second)
	for time.Now().Before(deadline) {
		select {
		case <-stopCh:
			return
		default:
		}
		conn, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", port), 1500*time.Millisecond)
		if err != nil {
			time.Sleep(80 * time.Millisecond)
			continue
		}
		if !wsClientHandshake(conn, port, "ws") {
			_ = conn.Close()
			time.Sleep(80 * time.Millisecond)
			continue
		}
		for {
			select {
			case <-stopCh:
				_ = conn.Close()
				return
			default:
			}
			opcode, payload, ok := readWSFrame(conn, stopCh)
			if !ok {
				_ = conn.Close()
				break
			}
			if opcode == 0x8 {
				_ = conn.Close()
				break
			}
			if opcode == 0x9 {
				_ = writeWSFrame(conn, 0xA, payload)
			}
		}
	}
}

func wsClientHandshake(conn net.Conn, port int, subproto string) bool {
	var key [16]byte
	_, _ = rand.Read(key[:])
	req := fmt.Sprintf("GET / HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n",
		port, base64.StdEncoding.EncodeToString(key[:]))
	if subproto != "" {
		req += "Sec-WebSocket-Protocol: " + subproto + "\r\n"
	}
	req += "\r\n"
	_ = conn.SetDeadline(time.Now().Add(2 * time.Second))
	if _, err := conn.Write([]byte(req)); err != nil {
		return false
	}
	var resp bytes.Buffer
	tmp := make([]byte, 1024)
	for !bytes.Contains(resp.Bytes(), []byte("\r\n\r\n")) {
		n, err := conn.Read(tmp)
		if n > 0 {
			resp.Write(tmp[:n])
		}
		if err != nil || resp.Len() > 16384 {
			return false
		}
	}
	firstLine, _, _ := bytes.Cut(resp.Bytes(), []byte("\r\n"))
	return bytes.Contains(firstLine, []byte("101 "))
}

func writeWSFrame(conn net.Conn, opcode byte, payload []byte) error {
	var mask [4]byte
	_, _ = rand.Read(mask[:])
	n := len(payload)
	var hdr bytes.Buffer
	hdr.WriteByte(0x80 | (opcode & 0x0F))
	switch {
	case n < 126:
		hdr.WriteByte(0x80 | byte(n))
	case n < 65536:
		hdr.WriteByte(0x80 | 126)
		_ = binary.Write(&hdr, binary.BigEndian, uint16(n))
	default:
		hdr.WriteByte(0x80 | 127)
		_ = binary.Write(&hdr, binary.BigEndian, uint64(n))
	}
	hdr.Write(mask[:])
	masked := make([]byte, n)
	for i := 0; i < n; i++ {
		masked[i] = payload[i] ^ mask[i%4]
	}
	hdr.Write(masked)
	_ = conn.SetWriteDeadline(time.Now().Add(2 * time.Second))
	_, err := conn.Write(hdr.Bytes())
	return err
}

func readExactWS(conn net.Conn, n int, stopCh <-chan struct{}) ([]byte, bool) {
	if n == 0 {
		return nil, true
	}
	buf := make([]byte, n)
	got := 0
	for got < n {
		select {
		case <-stopCh:
			return nil, false
		default:
		}
		_ = conn.SetReadDeadline(time.Now().Add(350 * time.Millisecond))
		k, err := conn.Read(buf[got:])
		if k > 0 {
			got += k
		}
		if err != nil {
			if ne, ok := err.(net.Error); ok && ne.Timeout() {
				continue
			}
			if err == io.EOF && got == n {
				return buf, true
			}
			return nil, false
		}
	}
	return buf, true
}

func readWSFrame(conn net.Conn, stopCh <-chan struct{}) (byte, []byte, bool) {
	hdr, ok := readExactWS(conn, 2, stopCh)
	if !ok {
		return 0, nil, false
	}
	opcode := hdr[0] & 0x0F
	masked := (hdr[1] & 0x80) != 0
	length := uint64(hdr[1] & 0x7F)
	if length == 126 {
		ext, ok := readExactWS(conn, 2, stopCh)
		if !ok {
			return 0, nil, false
		}
		length = uint64(binary.BigEndian.Uint16(ext))
	} else if length == 127 {
		ext, ok := readExactWS(conn, 8, stopCh)
		if !ok {
			return 0, nil, false
		}
		length = binary.BigEndian.Uint64(ext)
	}
	var mask []byte
	if masked {
		mask, ok = readExactWS(conn, 4, stopCh)
		if !ok {
			return 0, nil, false
		}
	}
	// Safety cap 32 MiB
	if length > 32*1024*1024 {
		return 0, nil, false
	}
	payload, ok := readExactWS(conn, int(length), stopCh)
	if !ok {
		return 0, nil, false
	}
	if masked {
		for i := range payload {
			payload[i] ^= mask[i%4]
		}
	}
	return opcode, payload, true
}
