// Independent TLS, HTTP/2 and HTTP/3 peer. Used only by verify_multiplex.py.
package main

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/tls"
	"crypto/x509"
	"encoding/pem"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"sync/atomic"
	"time"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/http3"
)

func check(err error) {
	if err != nil {
		panic(err)
	}
}

func read(name string) []byte {
	b, err := os.ReadFile(name)
	check(err)
	return b
}

// The kernel chooses a free TCP port independently of UDP.
func listenPair() (net.Listener, net.PacketConn) {
	for i := 0; i < 16; i++ {
		tcp, err := net.Listen("tcp4", "127.0.0.1:0")
		check(err)
		udp, err := net.ListenPacket("udp4", tcp.Addr().String())
		if err == nil {
			return tcp, udp
		}
		check(tcp.Close())
	}
	panic("no common TCP/UDP port")
}

func main() {
	if len(os.Args) == 4 && (os.Args[1] == "hpack" || os.Args[1] == "qpack") {
		checkCorpus(os.Args[2], os.Args[3], os.Args[1] == "qpack")
		return
	}
	roots := x509.NewCertPool()
	if !roots.AppendCertsFromPEM(read("root.pem")) {
		panic("invalid CA")
	}
	cfg := &tls.Config{RootCAs: roots, MinVersion: tls.VersionTLS13, CurvePreferences: []tls.CurveID{tls.X25519MLKEM768}}
	// Both endpoints require more than one MAX_STREAM_DATA and MAX_DATA update.
	limits := &quic.Config{MaxIncomingStreams: 16, InitialStreamReceiveWindow: 8192, InitialConnectionReceiveWindow: 16384}
	if len(os.Args) == 3 && os.Args[1] == "hrr" {
		checkHelloRetry("127.0.0.1:"+os.Args[2], cfg)
		return
	}
	if len(os.Args) == 3 {
		if os.Args[1] == os.Args[2] {
			addr := "127.0.0.1:" + os.Args[1]
			checkH3Expectations(addr, cfg)
			checkH2Expectations(addr, cfg)
			checkFrames(addr, cfg)
			checkRequests(addr, cfg)
			migration(addr, cfg)
			resumption(addr, cfg, false)
			if os.Getenv("JVAV_TEST_FLOW") == "1" {
				streamCredit(addr, cfg)
			}
		}
		body := bytes.Repeat([]byte("hello"), 20000)
		for _, version := range []int{2, 3} {
			port := os.Args[1]
			var tr http.RoundTripper = &http.Transport{TLSClientConfig: cfg.Clone(), ForceAttemptHTTP2: true}
			if version == 3 {
				tr = &http3.Transport{TLSClientConfig: cfg.Clone(), QUICConfig: limits, Dial: func(ctx context.Context, addr string, t *tls.Config, q *quic.Config) (*quic.Conn, error) {
					return dialLoopback(ctx, addr, t, q, true)
				}}
				if len(os.Args) == 3 {
					port = os.Args[2]
				}
			}
			client := &http.Client{Transport: tr, Timeout: 12 * time.Second}
			res, err := client.Post("https://127.0.0.1:"+port+"/echo", "application/octet-stream", bytes.NewReader(body))
			check(err)
			got, err := io.ReadAll(res.Body)
			check(err)
			res.Body.Close()
			if res.ProtoMajor != version || res.StatusCode != 200 || !bytes.Equal(body, got) {
				panic("unexpected echo")
			}
			fmt.Println(res.Proto, len(got))
			if version == 3 && os.Args[1] == os.Args[2] {
				shutdown("127.0.0.1:"+port, cfg)
			} else if version == 3 {
				resp, err := client.Get("https://127.0.0.1:" + port + "/stop")
				check(err)
				resp.Body.Close()
			}
			client.CloseIdleConnections()
		}
		return
	}
	leaf, _ := pem.Decode(read("leaf.pem"))
	cfg.Certificates = []tls.Certificate{{Certificate: [][]byte{leaf.Bytes}, PrivateKey: ed25519.NewKeyFromSeed(read("seed.bin"))}}
	if len(os.Args) > 1 && os.Args[1] == "credit" {
		serveCredit(cfg)
		return
	}
	if len(os.Args) > 1 && os.Args[1] == "alternatives" {
		serveAlternatives(cfg)
		return
	}
	if len(os.Args) > 1 && os.Args[1] == "responses" {
		serveResponses(cfg)
		return
	}
	l, u := listenPair()
	type connKey struct{}
	var retries atomic.Int32
	var reject atomic.Bool
	limits.Allow0RTT = true
	limits.GetConfigForClient = func(*quic.ClientInfo) (*quic.Config, error) {
		conf := limits.Clone()
		conf.Allow0RTT = !reject.Load()
		return conf, nil
	}
	handler := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		c, _ := r.Context().Value(connKey{}).(*quic.Conn)
		if c != nil && c.ConnectionState().Used0RTT {
			w.Header().Set("X-Early", "yes")
		}
		if r.URL.Path == "/too-early" {
			if retries.Add(1) == 1 {
				w.WriteHeader(http.StatusTooEarly)
				return
			}
			if retries.Load() == 2 {
				w.Header().Set("X-Retried", "yes")
			}
			reject.Store(true)
		}
		if r.TLS.DidResume {
			w.Header().Set("X-Resumed", "yes")
		}
		w.Header().Set("X-Protocol", r.Proto)
		w.Header().Set("X-Connection", r.RemoteAddr)
		io.Copy(w, r.Body)
	})
	tcp := &http.Server{TLSConfig: cfg.Clone(), Handler: handler}
	udp := &http3.Server{TLSConfig: cfg.Clone(), Handler: handler, QUICConfig: limits}
	udp.ConnContext = func(ctx context.Context, conn *quic.Conn) context.Context {
		return context.WithValue(ctx, connKey{}, conn)
	}
	go tcp.ServeTLS(l, "", "")
	if os.Getenv("JVAV_TEST_RETRY") != "" {
		transport := &quic.Transport{Conn: u, VerifySourceAddress: func(net.Addr) bool { return true }}
		listener, err := transport.ListenEarly(http3.ConfigureTLSConfig(cfg.Clone()), limits)
		check(err)
		defer transport.Close()
		go udp.ServeListener(listener)
	} else {
		go udp.Serve(u)
	}
	fmt.Println(l.Addr().(*net.TCPAddr).Port)
	io.Copy(io.Discard, os.Stdin)
	udp.Close()
	tcp.Close()
}
