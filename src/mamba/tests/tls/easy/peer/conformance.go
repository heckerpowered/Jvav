// Independent wire-level HTTP/3 checks. The QUIC client owns the TLS
// handshake and transport so errors are observed across a real socket.
package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"time"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/http3"
)

// All Go peers here target the IPv4 loopback listener. Keep both ends on
// that family, including resumed dials. DialAddr uses a wildcard socket
// that can be dual-stack even when the destination is an IPv4 literal.
func dialLoopback(ctx context.Context, addr string, cfg *tls.Config, q *quic.Config, early bool) (*quic.Conn, error) {
	remote, err := net.ResolveUDPAddr("udp4", addr)
	if err != nil {
		return nil, err
	}
	sock, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		return nil, err
	}
	dial := quic.Dial
	if early {
		dial = quic.DialEarly
	}
	conn, err := dial(ctx, sock, remote, cfg, q)
	if err != nil {
		sock.Close()
		return nil, err
	}
	// Dial and DialEarly leave the PacketConn in the caller's care.
	context.AfterFunc(conn.Context(), func() { sock.Close() })
	return conn, nil
}

func connect(ctx context.Context, addr string, cfg *tls.Config) *quic.Conn {
	conf := cfg.Clone()
	conf.NextProtos = []string{"h3"}
	conn, err := dialLoopback(ctx, addr, conf, nil, false)
	check(err)
	return conn
}

func migration(addr string, cfg *tls.Config) {
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	udp, err := net.ListenPacket("udp4", "127.0.0.1:0")
	check(err)
	defer udp.Close()
	// Both transports must route the client's connection IDs. A regular Dial
	// reserves a single-use zero-length ID for the original UDP socket.
	first, err := net.ListenPacket("udp4", "127.0.0.1:0")
	check(err)
	defer first.Close()
	current := &quic.Transport{Conn: first, ConnectionIDLength: 8}
	defer current.Close()
	next := &quic.Transport{Conn: udp, ConnectionIDLength: 8}
	defer next.Close()
	remote, err := net.ResolveUDPAddr("udp4", addr)
	check(err)
	conf := cfg.Clone()
	conf.NextProtos = []string{"h3"}
	conn, err := current.Dial(ctx, remote, conf, nil)
	check(err)
	defer conn.CloseWithError(0, "")
	client := (&http3.Transport{}).NewClientConn(conn)
	echo := func(payload string) {
		req, err := http.NewRequestWithContext(ctx, "POST", "https://"+addr+"/echo", bytes.NewBufferString(payload))
		check(err)
		res, err := client.RoundTrip(req)
		check(err)
		defer res.Body.Close()
		body, err := io.ReadAll(res.Body)
		check(err)
		if res.ProtoMajor != 3 || res.StatusCode != 200 || string(body) != payload {
			panic("migration echo failed")
		}
	}
	echo("before migration")
	path, err := conn.AddPath(next)
	check(err)
	check(path.Probe(ctx))
	check(path.Switch())
	echo("after migration")
	if conn.LocalAddr().(*net.UDPAddr).Port != udp.LocalAddr().(*net.UDPAddr).Port {
		panic("path did not change")
	}
	fmt.Println("HTTP/3 active migration passed")
}

type frameCase struct {
	name string
	uni  bool
	wire string
	fin  bool
	code quic.ApplicationErrorCode
}

func checkFrame(addr string, cfg *tls.Config, test frameCase) {
	ctx, cancel := context.WithTimeout(context.Background(), 6*time.Second)
	defer cancel()
	conn := connect(ctx, addr, cfg)
	defer conn.CloseWithError(0, "")
	wire, err := hex.DecodeString(test.wire)
	check(err)
	var writer io.WriteCloser
	if test.uni {
		writer, err = conn.OpenUniStreamSync(ctx)
	} else {
		writer, err = conn.OpenStreamSync(ctx)
	}
	check(err)
	_, err = writer.Write(wire)
	check(err)
	if test.fin {
		check(writer.Close())
	}
	select {
	case <-ctx.Done():
		panic(fmt.Sprintf("%s: no application error", test.name))
	case <-conn.Context().Done():
		var appErr *quic.ApplicationError
		cause := context.Cause(conn.Context())
		if !errors.As(cause, &appErr) || !appErr.Remote || appErr.ErrorCode != test.code {
			panic(fmt.Sprintf("%s: got %v, expected 0x%x", test.name, cause, test.code))
		}
	}
}

func checkFrames(addr string, cfg *tls.Config) {
	tests := []frameCase{
		{"client push stream", true, "01", false, 0x103},
		{"closed control stream", true, "000400", true, 0x104},
		{"second SETTINGS", true, "0004000400", false, 0x105},
		{"invalid GOAWAY length", true, "0004000700", false, 0x106},
		{"increasing client GOAWAY", true, "000400070107070101070101070100070102", false, 0x108},
		{"decreasing MAX_PUSH_ID", true, "0004000d01010d0100", false, 0x108},
		{"reserved setting", true, "0004020200", false, 0x109},
		{"duplicate setting", true, "00040406010602", false, 0x109},
		{"missing SETTINGS", true, "00070100", false, 0x10a},
		{"DATA before HEADERS", false, "0000", false, 0x105},
		{"incomplete frame", false, "01030000", true, 0x106},
		{"invalid field index", false, "01040000ff24", false, 0x200},
		{"invalid encoder instruction", true, "023fe21f", false, 0x201},
		{"invalid decoder instruction", true, "0300", false, 0x202},
		{"encoder integer above 62 bits", true, "023fe1ffffffffffffff3f", false, 0x201},
		{"encoder literal beyond table limit", true, "025fe27f", false, 0x201},
		{"decoder integer above 62 bits", true, "033fc1ffffffffffffff3f", false, 0x202},
	}
	for _, test := range tests {
		checkFrame(addr, cfg, test)
	}
	fmt.Printf("%d HTTP/3 wire error codes passed\n", len(tests))
}

func checkHelloRetry(addr string, cfg *tls.Config) {
	// The first ClientHello announces P-256 but only sends a hybrid share.
	cfg.CurvePreferences = []tls.CurveID{tls.X25519MLKEM768, tls.CurveP256}
	resumption(addr, cfg, true)
	tr := &http.Transport{TLSClientConfig: cfg.Clone(), ForceAttemptHTTP2: true}
	defer tr.CloseIdleConnections()
	client := http.Client{Transport: tr, Timeout: 12 * time.Second}
	res, err := client.Get("https://" + addr + "/stop")
	check(err)
	data, err := io.ReadAll(res.Body)
	check(err)
	check(res.Body.Close())
	if res.ProtoMajor != 2 || res.StatusCode != 200 || string(data) != "done" || !res.TLS.HelloRetryRequest || res.TLS.CurveID != tls.CurveP256 {
		panic("HTTP/2 did not negotiate P-256 via a retry")
	}
	fmt.Println("HTTP/2 P-256 key share retry passed")
}

func resumption(addr string, cfg *tls.Config, retry bool) {
	conf := cfg.Clone()
	conf.ClientSessionCache = tls.NewLRUClientSessionCache(2)
	for i := 0; i < 3; i++ {
		var conn *quic.Conn
		tr := &http3.Transport{TLSClientConfig: conf, Dial: func(ctx context.Context, addr string, t *tls.Config, q *quic.Config) (*quic.Conn, error) {
			c, err := dialLoopback(ctx, addr, t, q, true)
			conn = c
			return c, err
		}}
		client := &http.Client{Transport: tr, Timeout: 8 * time.Second}
		method := http.MethodGet
		if i == 2 {
			method = http3.MethodGet0RTT
		}
		req, err := http.NewRequest(method, "https://"+addr+"/resume", nil)
		check(err)
		resp, err := client.Do(req)
		check(err)
		data, err := io.ReadAll(resp.Body)
		check(err)
		resp.Body.Close()
		check(tr.Close())
		if conn == nil || conn.ConnectionState().Used0RTT != (i > 0 && !retry) {
			panic("unexpected 0-RTT acceptance")
		}
		expected := "resumed"
		if i == 2 && !retry {
			expected = "early"
		}
		if resp.TLS == nil || resp.TLS.HelloRetryRequest != retry || (retry && resp.TLS.CurveID != tls.CurveP256) {
			panic("unexpected HTTP/3 HelloRetryRequest result")
		}
		if string(data) != expected || resp.TLS.DidResume != (i > 0) {
			panic(fmt.Sprintf("unexpected TLS resumption on handshake %d", i))
		}
	}
	if retry {
		fmt.Println("HTTP/3 P-256 key share retry and two resumptions without early data passed")
	} else {
		fmt.Println("HTTP/3 server resumed and accepted 0-RTT")
	}
}

// This client is bound to a single QUIC connection. A fresh dial cannot
// hide failure to return MAX_STREAMS or MAX_DATA credit.
func streamCredit(addr string, cfg *tls.Config) {
	ctx, cancel := context.WithTimeout(context.Background(), 150*time.Second)
	defer cancel()
	conn := connect(ctx, addr, cfg)
	defer conn.CloseWithError(0, "")
	client := (&http3.Transport{}).NewClientConn(conn)
	const requests = 102
	body := make([]byte, 192*1024)
	for i := 0; i < requests; i++ {
		body[0] = byte(i)
		req, err := http.NewRequestWithContext(ctx, "POST", "https://"+addr+"/echo", bytes.NewReader(body))
		check(err)
		resp, err := client.RoundTrip(req)
		check(err)
		data, err := io.ReadAll(resp.Body)
		check(err)
		check(resp.Body.Close())
		if resp.StatusCode != 200 || !bytes.Equal(data, body) {
			panic(fmt.Sprintf("HTTP/3 server stream credit failed after %d requests", i))
		}
	}
	fmt.Println("HTTP/3 server reused a connection for", requests, "streams and", len(body)*requests, "bytes in each direction")
}
