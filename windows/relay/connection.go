package main

import (
	"bufio"
	"crypto/tls"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"sync"
	"sync/atomic"
	"time"

	"golang.org/x/net/websocket"
)

type bufferedConnection struct {
	net.Conn
	reader *bufio.Reader
}

func (c bufferedConnection) Read(p []byte) (int, error) { return c.reader.Read(p) }

func openWebSocket(c config) (*websocket.Conn, error) {
	e, _ := url.Parse(c.endpoint)
	wsConfig, err := websocket.NewConfig(c.endpoint, "https://"+e.Host)
	if err != nil {
		return nil, err
	}
	wsConfig.Header.Set("Authorization", "Bearer "+c.token)
	wsConfig.Header.Set("X-WindowsStream-Role", c.role)
	wsConfig.Header.Set("X-WindowsStream-Device", c.device)
	if c.enrollment != "" {
		wsConfig.Header.Set("X-WindowsStream-Enrollment", c.enrollment)
		wsConfig.Header.Set("X-WindowsStream-Viewer-Hash", c.viewerHash)
	}

	address := c.server
	if c.httpProxy != "" {
		address = c.httpProxy
	}
	conn, err := net.DialTimeout("tcp", address, 4*time.Second)
	if err != nil {
		return nil, err
	}
	if tcp, ok := conn.(*net.TCPConn); ok {
		_ = tcp.SetKeepAlive(true)
		_ = tcp.SetKeepAlivePeriod(15 * time.Second)
		_ = tcp.SetNoDelay(true)
	}
	connected := false
	defer func() {
		if !connected {
			_ = conn.Close()
		}
	}()
	_ = conn.SetDeadline(time.Now().Add(5 * time.Second))
	if c.httpProxy != "" {
		if _, err := fmt.Fprintf(conn, "CONNECT %s HTTP/1.1\r\nHost: %s\r\n\r\n", c.server, c.server); err != nil {
			return nil, err
		}
		reader := bufio.NewReader(conn)
		response, err := http.ReadResponse(reader, &http.Request{Method: http.MethodConnect})
		if err != nil {
			return nil, err
		}
		_ = response.Body.Close()
		if response.StatusCode != http.StatusOK {
			return nil, fmt.Errorf("内网代理返回 HTTP %d", response.StatusCode)
		}
		conn = bufferedConnection{Conn: conn, reader: reader}
	}
	secure := tls.Client(conn, &tls.Config{
		ServerName: e.Hostname(), MinVersion: tls.VersionTLS12, NextProtos: []string{"http/1.1"},
	})
	if err := secure.Handshake(); err != nil {
		return nil, err
	}
	socket, err := websocket.NewClient(wsConfig, secure)
	if err != nil {
		return nil, err
	}
	socket.PayloadType = websocket.BinaryFrame
	_ = socket.SetDeadline(time.Time{})
	connected = true
	return socket, nil
}

const (
	paired byte = iota + 1
	offline
	busy
	waitExpired
)

func waitStatus(socket *websocket.Conn, timeout time.Duration) (byte, error) {
	_ = socket.SetReadDeadline(time.Now().Add(timeout))
	var data [1]byte
	_, err := io.ReadFull(socket, data[:])
	_ = socket.SetReadDeadline(time.Time{})
	return data[0], err
}

func bridge(local net.Conn, remote *websocket.Conn) {
	const idleTimeout = 45 * time.Second
	var lastActivity atomic.Int64
	lastActivity.Store(time.Now().UnixNano())

	stopCh := make(chan struct{})
	var closeOnce sync.Once
	abortAll := func() {
		closeOnce.Do(func() {
			close(stopCh)
			_ = local.Close()
			_ = remote.SetDeadline(time.Now())
			_ = remote.Close()
		})
	}

	// 空闲超时看门狗：WindowsStream 每 500ms 有心跳，若 45 秒无任何双向字节往来说明 NAT 静默断连。
	go func() {
		ticker := time.NewTicker(5 * time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-stopCh:
				return
			case now := <-ticker.C:
				if now.UnixNano()-lastActivity.Load() > int64(idleTimeout) {
					abortAll()
					return
				}
			}
		}
	}()

	copyWithTouch := func(dst io.Writer, src io.Reader) {
		buf := make([]byte, 32*1024)
		for {
			n, rerr := src.Read(buf)
			if n > 0 {
				lastActivity.Store(time.Now().UnixNano())
				if _, werr := dst.Write(buf[:n]); werr != nil {
					return
				}
				lastActivity.Store(time.Now().UnixNano())
			}
			if rerr != nil {
				return
			}
		}
	}

	done := make(chan struct{})
	go func() {
		copyWithTouch(local, remote)
		// 优先尝试本地 TCP 半关闭，避免截断正在刷出的尾部响应。
		if tcp, ok := local.(*net.TCPConn); ok {
			_ = tcp.CloseWrite()
		}
		time.AfterFunc(200*time.Millisecond, abortAll)
		close(done)
	}()
	copyWithTouch(remote, local)
	abortAll()
	<-done
}
