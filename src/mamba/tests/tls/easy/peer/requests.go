// HTTP/3 request-stream checks over quic-go. Keep a single connection
// through all stream errors, including a subsequent successful request.
package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"strings"
	"time"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/quicvarint"
)

func framePayload(kind byte, wire string) []byte {
	data, err := hex.DecodeString(wire)
	check(err)
	return append(quicvarint.Append([]byte{kind}, uint64(len(data))), data...)
}

func sendRequest(ctx context.Context, conn *quic.Conn, wire []byte) *quic.Stream {
	st, err := conn.OpenStreamSync(ctx)
	check(err)
	deadline, _ := ctx.Deadline()
	check(st.SetDeadline(deadline))
	if len(wire) > 0 {
		_, err = st.Write(wire)
		check(err)
	}
	check(st.Close())
	return st
}

// Open the recommended initial number of streams without waiting for
// additional credit. Deliver the highest stream first, implicitly opening
// its predecessors, then complete each with a distinct response.
func parallelRequests(addr string, cfg *tls.Config) {
	ctx, cancel := context.WithTimeout(context.Background(), 25*time.Second)
	defer cancel()
	conn := connect(ctx, addr, cfg)
	defer conn.CloseWithError(0x100, "")
	writeControl(ctx, conn, []byte{0, 4, 0})
	deadline, _ := ctx.Deadline()
	var streams [100]*quic.Stream
	for i := range streams {
		st, err := conn.OpenStream()
		check(err)
		check(st.SetDeadline(deadline))
		streams[i] = st
	}
	for i := len(streams) - 1; i >= 0; i-- {
		req := framePayload(1, "0000d4d750016151052f6563686f")
		_, err := streams[i].Write(append(req, 0, 1, byte(i)))
		check(err)
		check(streams[i].Close())
		if i == len(streams)-1 {
			// The request with the largest ID must be independently usable.
			checkEcho(streams[i], byte(i))
		}
	}
	for i, st := range streams[:len(streams)-1] {
		checkEcho(st, byte(i))
	}
	fmt.Println("HTTP/3 100 initially available streams, highest ID first passed")
}

func checkEcho(st *quic.Stream, value byte) {
	data, err := io.ReadAll(st)
	check(err)
	if len(data) < 6 || data[0] != 1 || !bytes.HasSuffix(data, []byte{0, 1, value}) {
		panic(fmt.Sprintf("incorrect echo on stream %d", st.StreamID()))
	}
}

func checkRequests(addr string, cfg *tls.Config) {
	parallelRequests(addr, cfg)
	ctx, cancel := context.WithTimeout(context.Background(), 25*time.Second)
	defer cancel()
	conn := connect(ctx, addr, cfg)
	defer conn.CloseWithError(0x100, "")
	// Force a control frame to span multiple flow-control windows. Later
	// verify another frame on this same stream was actually processed.
	control := writeControl(ctx, conn, []byte{0, 4, 3, 6, 0x42, 0, 0x21, 0x80, 2, 0, 0})
	deadline, _ := ctx.Deadline()
	check(control.SetWriteDeadline(deadline))
	_, err := control.Write(make([]byte, 131072))
	check(err)
	const base = "0000d1d7500161c1" // GET https://a/
	header := func(block string) []byte { return framePayload(1, block) }
	cases := []struct {
		name    string
		request []byte
		code    quic.StreamErrorCode
	}{
		{"empty request", nil, 0x10d},
		{"grease alone", framePayload(0x21, "abcd"), 0x10d},
		{"missing pseudo fields", header("0000"), 0x10e},
		{"missing method", header("0000d7500161c1"), 0x10e},
		{"missing authority", header("0000d1d7c1"), 0x10e},
		{"missing scheme", header("0000d1500161c1"), 0x10e},
		{"missing path", header("0000d1d7500161"), 0x10e},
		{"duplicate method", header(base + "d1"), 0x10e},
		{"response pseudo field", header(base + "d9"), 0x10e},
		{"uppercase field", header(base + "21580176"), 0x10e},
		{"pseudo after regular", header("0000d1d750016121780176c1"), 0x10e},
		{"leading whitespace", header(base + "2178022076"), 0x10e},
		{"line break", header(base + "2178010a"), 0x10e},
		{"host conflict", header(base + "24686f73740162"), 0x10e},
		{"connection field", header(base + "2703636f6e6e656374696f6e0176"), 0x10e},
		{"forbidden TE", header(base + "2274650176"), 0x10e},
		{"wrong content length", header(base + "540131"), 0x10e},
		{"data exceeding length", append(header(base+"c4"), 0, 1, 'x'), 0x10e},
		{"pseudo in trailer", append(header(base), header("0000c1")...), 0x10e},
		{"QPACK field index exceeds 62 bits", header("0000ffc1ffffffffffffff3f"), 0x200},
		{"QPACK insert count exceeds 62 bits", header("ff81feffffffffffff3f00"), 0x200},
		{"QPACK oversized literal", header(base + "21787f82ff07"), 0x200},
		{"field section above receive limit", header(base + strings.Repeat("dd", 2048)), 0x10c},
		{"response above advertised field limit", header("0000d1d750016151052f77696465"), 0x107},
	}
	for _, test := range cases {
		stream := sendRequest(ctx, conn, test.request)
		data, err := io.ReadAll(stream)
		var streamErr *quic.StreamError
		if !errors.As(err, &streamErr) || !streamErr.Remote || streamErr.ErrorCode != test.code || len(data) != 0 {
			panic(fmt.Sprintf("%s: got %v, %x, expected 0x%x", test.name, err, data, test.code))
		}
	}

	// RFC 9114 erratum 7014. Leading empty segments belong to the path.
	for _, route := range []struct{ path, status string }{
		{"/resume", "200"},
		{"//resume", "404"},
		{"//resume?k=1", "404"},
		{"///resume", "404"},
		{"//", "404"},
		{"/%2Fresume", "404"},
		{"/resume?x=//", "200"},
	} {
		request := header(fmt.Sprintf("0000d1d750016151%02x%x", len(route.path), route.path))
		stream := sendRequest(ctx, conn, request)
		expectH3Status(stream, route.status)
		_, err = io.Copy(io.Discard, stream)
		check(err)
	}

	// A future dynamic entry holds this POST while another stream completes.
	// The server has received no encoder instructions yet.
	post := func(block string) *quic.Stream {
		request := append(header(block), framePayload(0x21, "ff")...)
		return sendRequest(ctx, conn, append(request, 0, 2, 'o', 'k'))
	}
	blocked := post("0200d4d78051052f6563686f")
	readEcho := func(st *quic.Stream) {
		data, err := io.ReadAll(st)
		check(err)
		if len(data) < 5 || data[0] != 1 || !bytes.HasSuffix(data, []byte{0, 2, 'o', 'k'}) {
			panic(fmt.Sprintf("expected a complete echo on stream %d, got %x", st.StreamID(), data))
		}
	}
	readEcho(post("0000d4d750016151052f6563686f"))
	// Capacity 64 and Insert With Name Reference to static :authority.
	writeControl(ctx, conn, []byte{2, 0x3f, 0x21, 0xc0, 1, 'a'})
	readEcho(blocked)
	// Erratum 7780 permits decreasing and repeated GOAWAY push IDs.
	// Duplicate SETTINGS must still be the first control stream error.
	_, err = control.Write([]byte{7, 1, 7, 7, 1, 1, 7, 1, 1, 7, 1, 0, 4, 0})
	check(err)
	select {
	case <-ctx.Done():
		panic("no error for duplicate SETTINGS after unknown frame")
	case <-conn.Context().Done():
		var appErr *quic.ApplicationError
		cause := context.Cause(conn.Context())
		if !errors.As(cause, &appErr) || !appErr.Remote || appErr.ErrorCode != 0x105 {
			panic(fmt.Sprintf("unexpected error after unknown frame: %v", cause))
		}
	}
	fmt.Println("HTTP/3 path routing and nonincreasing GOAWAY push IDs passed")
	fmt.Printf("%d HTTP/3 request errors, stream reuse, QPACK unblocking and large extension passed\n", len(cases))
}
