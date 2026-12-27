// RFC 7838. The TCP and UDP listeners deliberately use different ports.
package main

import (
	"bufio"
	"crypto/tls"
	"encoding/binary"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"time"

	"github.com/quic-go/quic-go/http3"
	"golang.org/x/net/http2"
)

func advertise(fr *http2.Framer, id uint32, origin, field string) {
	payload := binary.BigEndian.AppendUint16(nil, uint16(len(origin)))
	payload = append(payload, origin...)
	payload = append(payload, field...)
	check(fr.WriteRawFrame(10, 0, id, payload))
}

func announceH2(c net.Conn, origin, field string) {
	defer c.Close()
	check(c.SetDeadline(time.Now().Add(30 * time.Second)))
	preface := make([]byte, len(http2.ClientPreface))
	_, err := io.ReadFull(c, preface)
	check(err)
	if string(preface) != http2.ClientPreface {
		panic("expected HTTP/2 preface")
	}
	fr := http2.NewFramer(c, c)
	check(fr.WriteSettings())
	for {
		f, err := fr.ReadFrame()
		check(err)
		switch v := f.(type) {
		case *http2.SettingsFrame:
			if !v.IsAck() {
				check(fr.WriteSettingsAck())
			}
		case *http2.HeadersFrame:
			id := v.StreamID
			switch id {
			case 1:
				advertise(fr, 0, "", field)
				advertise(fr, 0, "https://other.invalid", field)
				advertise(fr, 1, origin, field)
				check(fr.WriteRawFrame(10, 0, id, []byte{0, 32, 0}))
			case 3:
				advertise(fr, 3, "", field)
			case 5:
				advertise(fr, 0, origin, field)
			default:
				panic("expected the advertised HTTP/3 service")
			}
			check(fr.WriteHeaders(http2.HeadersFrameParam{StreamID: id, BlockFragment: []byte{0x88}, EndHeaders: true, EndStream: true}))
			if id == 5 {
				return
			}
		}
	}
}

func serveAlternatives(cfg *tls.Config) {
	l, err := net.Listen("tcp4", "127.0.0.1:0")
	check(err)
	defer l.Close()
	udp, err := net.ListenPacket("udp4", "127.0.0.1:0")
	check(err)
	if udp.LocalAddr().String() == l.Addr().String() {
		// Hold this UDP socket until the replacement has a distinct port.
		defer udp.Close()
		udp, err = net.ListenPacket("udp4", "127.0.0.1:0")
		check(err)
	}
	defer udp.Close()
	host := l.Addr().String()
	advertised := udp.LocalAddr().String()
	field := fmt.Sprintf("h3=\"%s\"; ma=120", advertised)
	server := &http3.Server{TLSConfig: cfg.Clone(), Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Host != host || r.Header.Get("Alt-Used") != advertised || r.ProtoMajor != 3 {
			http.Error(w, "invalid origin or Alt-Used", 400)
			return
		}
		if r.URL.Path == "/wrong" {
			w.Header().Set("Alt-Svc", field)
			w.WriteHeader(421)
			return
		}
		w.Header().Set("Alt-Svc", "clear")
		io.WriteString(w, "alternate")
	})}
	defer server.Close()
	go server.Serve(udp)
	fmt.Println(l.Addr().(*net.TCPAddr).Port)
	cfg.NextProtos = []string{"h2"}
	conn, err := l.Accept()
	check(err)
	announceH2(tls.Server(conn, cfg.Clone()), "https://"+host, field)
	// The next connection must follow an HTTP/1.1-only negotiation.
	cfg.NextProtos = []string{"http/1.1"}
	conn, err = l.Accept()
	check(err)
	tcp := tls.Server(conn, cfg)
	check(tcp.SetDeadline(time.Now().Add(20 * time.Second)))
	req, err := http.ReadRequest(bufio.NewReader(tcp))
	check(err)
	req.Body.Close()
	if req.Host != host {
		panic("wrong HTTP/1.1 Host")
	}
	_, err = fmt.Fprintf(tcp, "HTTP/1.1 200 OK\r\nContent-Length: 0\r\nConnection: close\r\nAlt-Svc: h2=\":443\"\r\nAlt-Svc: %s\r\n\r\n", field)
	check(err)
	tcp.Close()
	// Wait until the client has consumed the last HTTP/3 response.
	io.Copy(io.Discard, os.Stdin)
}
