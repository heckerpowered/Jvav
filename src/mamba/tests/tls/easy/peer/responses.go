// HTTP/3 response and control-stream sequences for the Jvav client.
// quic-go supplies packet protection, flow control and actual UDP I/O.
package main

import (
	"context"
	"crypto/tls"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net"
	"strings"
	"time"

	"github.com/quic-go/quic-go"
)

type responseCase struct {
	name string
	mode string
	wire string
	fin  bool
	code uint64
}

func serveResponses(cfg *tls.Config) {
	cfg.NextProtos = []string{"h3"}
	// u and c require a connection close. s additionally verifies that
	// a subsequent stream on the same connection can still succeed.
	tests := []responseCase{
		{"unrequested push", "u", "0100", false, 0x108},
		{"missing SETTINGS", "u", "00070100", false, 0x10a},
		{"closed control", "u", "000400", true, 0x104},
		{"closed encoder", "u", "02", true, 0x104},
		{"closed decoder", "u", "03", true, 0x104},
		{"second SETTINGS", "u", "0004000400", false, 0x105},
		{"reserved setting", "u", "0004020401", false, 0x109},
		{"repeated unknown setting", "u", "00040a8000ffff008000ffff01", false, 0x109},
		{"invalid GOAWAY ID", "u", "000400070101", false, 0x108},
		{"increasing GOAWAY", "u", "000400070104070108", false, 0x108},
		{"GOAWAY tail", "u", "00040007020400", false, 0x106},
		{"server MAX_PUSH_ID", "u", "0004000d0100", false, 0x105},
		{"unsolicited cancellation", "u", "000400030100", false, 0x108},
		{"encoder capacity", "u", "023fe21f", false, 0x201},
		{"unknown acknowledgment", "u", "0380", false, 0x202},
		{"encoder integer exceeds 62 bits", "u", "023fe1ffffffffffffff3f", false, 0x201},
		{"encoder literal beyond table limit", "u", "025fe27f", false, 0x201},
		{"decoder integer exceeds 62 bits", "u", "033fc1ffffffffffffff3f", false, 0x202},
		{"DATA first", "c", "0000", false, 0x105},
		{"reserved HTTP/2 frame", "c", "0200", false, 0x105},
		{"SETTINGS on request", "c", "0400", false, 0x105},
		{"PUSH_PROMISE without credit", "c", "050100", false, 0x108},
		{"PUSH_PROMISE without push ID", "c", "0500", false, 0x106},
		{"short PUSH_PROMISE ID", "c", "050140", false, 0x106},
		{"PUSH_PROMISE ends within ID", "c", "0504c0", true, 0x106},
		{"truncated frame", "c", "01030000", true, 0x106},
		{"truncated frame length", "c", "0140", true, 0x106},
		{"bad QPACK index", "c", "01040000ff24", false, 0x200},
		{"QPACK field index exceeds 62 bits", "l", "010c0000ffc1ffffffffffffff3f", false, 0x200},
		{"QPACK insert count exceeds 62 bits", "l", "010bff81feffffffffffff3f00", false, 0x200},
		{"QPACK oversized literal", "l", "01090000d921787f82ff07", false, 0x200},
		{"length on 103", "s", "01040000d8c4", false, 0x10e},
		{"length on 204", "s", "01050000ff01c4", false, 0x10e},
		{"body on 205", "s", "010800005f0a03323035000178", false, 0x10e},
		{"data beyond content length", "s", "01040000d9c4000178", false, 0x10e},
		{"field section above receive limit", "l", "0148030000d9" + strings.Repeat("dd", 2048), false, 0x10c},
		{"oversized encoded section", "l", "0180020001", false, 0x10c},
		{"304 with representation length", "e", "01070000da54023130", true, 0},
		{"missing status", "s", "01020000", false, 0x10e},
		{"duplicate status", "s", "01040000d9d9", false, 0x10e},
		{"request pseudo field", "s", "01040000d9d1", false, 0x10e},
		{"uppercase field", "s", "01070000d921580176", false, 0x10e},
		{"leading whitespace", "s", "01080000d92178022076", false, 0x10e},
		{"pseudo in trailer", "s", "01030000d901030000d9", false, 0x10e},
		{"informational, unknown, response and trailer", "v", "01030000d81f010001030000d900026f6b0106000021780176", true, 0},
		{"grease stream before SETTINGS", "g", "21000102", true, 0},
		{"empty stream before SETTINGS", "g", "", true, 0},
		{"partial stream type before SETTINGS", "g", "40", true, 0},
		{"partial push header before SETTINGS", "g", "0140", true, 0},
		{"larger nonzero QPACK capacity after 0-RTT", "r", "000406014065064100", false, 0x202},
		{"lower field limit after 0-RTT", "r", "0004060140640640ff", false, 0x109},
		{"omitted field limit after 0-RTT", "r", "000403014064", false, 0x109},
	}
	listener, err := quic.ListenAddr("127.0.0.1:0", cfg, &quic.Config{Allow0RTT: true})
	check(err)
	defer listener.Close()
	var modes string
	for _, test := range tests {
		modes += test.mode
	}
	fmt.Println(listener.Addr().(*net.UDPAddr).Port, modes)
	for _, test := range tests {
		serveResponse(listener, test)
	}
	fmt.Printf("%d independent HTTP/3 client frame sequences passed\n", len(tests))
}

func requestStream(ctx context.Context, c *quic.Conn) *quic.Stream {
	st, err := c.AcceptStream(ctx)
	check(err)
	data, err := io.ReadAll(st)
	check(err)
	if len(data) < 4 || data[0] != 1 {
		panic("expected request HEADERS")
	}
	return st
}

func writeControl(ctx context.Context, c *quic.Conn, data []byte) *quic.SendStream {
	st, err := c.OpenUniStreamSync(ctx)
	check(err)
	_, err = st.Write(data)
	check(err)
	return st
}

func writeOK(st *quic.Stream) {
	_, err := st.Write([]byte{1, 3, 0, 0, 0xd9, 0, 2, 'o', 'k'})
	check(err)
	check(st.Close())
}

func primeSettings(ctx context.Context, listener *quic.Listener) {
	c, err := listener.Accept(ctx)
	check(err)
	defer c.CloseWithError(0x100, "")
	st := requestStream(ctx, c)
	// Set QPACK table capacity 100 and field section size 256.
	writeControl(ctx, c, []byte{0, 4, 6, 1, 0x40, 100, 6, 0x41, 0})
	writeOK(st)
	expectResponseClose(ctx, c, "initial settings", 0x100)
}

func serveResponse(listener *quic.Listener, test responseCase) {
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	if test.mode == "r" {
		primeSettings(ctx, listener)
	}
	c, err := listener.Accept(ctx)
	check(err)
	defer c.CloseWithError(0x100, "")
	if test.mode == "r" && (!c.ConnectionState().Used0RTT || !c.ConnectionState().TLS.DidResume) {
		panic(test.name + ": the peer did not resume with early data")
	}
	st := requestStream(ctx, c)
	data, err := hex.DecodeString(test.wire)
	check(err)
	control := []byte{0, 4, 0}
	if test.mode == "u" || test.mode == "g" || test.mode == "r" {
		u := writeControl(ctx, c, data)
		if test.fin {
			check(u.Close())
		}
	} else {
		writeControl(ctx, c, control)
		_, err = st.Write(data)
		check(err)
		if test.fin {
			check(st.Close())
		}
	}
	streamError := test.mode == "s" || test.mode == "l"
	if streamError {
		select {
		case <-ctx.Done():
			panic(test.name + ": no STOP_SENDING")
		case <-st.Context().Done():
			var streamErr *quic.StreamError
			cause := context.Cause(st.Context())
			if !errors.As(cause, &streamErr) || !streamErr.Remote || uint64(streamErr.ErrorCode) != test.code {
				panic(fmt.Sprintf("%s: got %v instead of stream error 0x%x", test.name, cause, test.code))
			}
		}
		st = requestStream(ctx, c)
	}
	if test.mode == "g" {
		writeControl(ctx, c, control)
	}
	if streamError || test.mode == "g" {
		writeOK(st)
	}
	expected := test.code
	if test.mode == "v" || test.mode == "e" || streamError || test.mode == "g" {
		expected = 0x100
	}
	expectResponseClose(ctx, c, test.name, expected)
}

func expectResponseClose(ctx context.Context, c *quic.Conn, name string, expected uint64) {
	select {
	case <-ctx.Done():
		panic(name + ": missing close")
	case <-c.Context().Done():
		var appErr *quic.ApplicationError
		cause := context.Cause(c.Context())
		if !errors.As(cause, &appErr) || !appErr.Remote || uint64(appErr.ErrorCode) != expected {
			panic(fmt.Sprintf("%s: got %v instead of application error 0x%x", name, cause, expected))
		}
	}
}
