// Keep the upload open until the origin responds. Ordinary request
// helpers can hide a missing 100 Continue by timing out and sending DATA.
package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"io"
	"time"

	"github.com/quic-go/qpack"
	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/quicvarint"
	"golang.org/x/net/http2"
	"golang.org/x/net/http2/hpack"
)

type expectation struct {
	value, status string
}

var expectations = []expectation{
	{"100-continue", "100"},
	{"unsupported", "417"},
	{"100-continue, unsupported", "417"},
	{"", "501"}, // CONNECT to an origin server without tunnel support
	{"100-Continue, 100-continue", "100"},
}

func (test expectation) fields(addr string) []field {
	if test.value == "" {
		return []field{{":method", "CONNECT"}, {":authority", addr}}
	}
	return []field{{":method", "POST"}, {":scheme", "https"}, {":authority", addr}, {":path", "/echo"}, {"expect", test.value}, {"content-length", "2"}}
}

func nextH2(f *http2.Framer, id uint32) http2.Frame {
	for {
		frame, err := f.ReadFrame()
		check(err)
		switch v := frame.(type) {
		case *http2.SettingsFrame:
			if !v.IsAck() {
				check(f.WriteSettingsAck())
			}
		case *http2.PingFrame:
			if !v.IsAck() {
				check(f.WritePing(true, v.Data))
			}
		default:
			if frame.Header().StreamID != id {
				panic(fmt.Sprintf("unexpected HTTP/2 frame %v waiting for stream %d", frame.Header(), id))
			}
			return frame
		}
	}
}

func checkH2Expectations(addr string, cfg *tls.Config) {
	conf := cfg.Clone()
	conf.NextProtos = []string{"h2"}
	c, err := tls.Dial("tcp4", addr, conf)
	check(err)
	defer c.Close()
	check(c.SetDeadline(time.Now().Add(10 * time.Second)))
	_, err = io.WriteString(c, http2.ClientPreface)
	check(err)
	f := http2.NewFramer(c, c)
	f.ReadMetaHeaders = hpack.NewDecoder(4096, nil)
	check(f.WriteSettings())
	var block bytes.Buffer
	enc := hpack.NewEncoder(&block)
	for i, test := range expectations {
		id := uint32(i*2 + 1)
		block.Reset()
		for _, h := range test.fields(addr) {
			check(enc.WriteField(hpack.HeaderField{Name: h.name, Value: h.value}))
		}
		check(f.WriteHeaders(http2.HeadersFrameParam{StreamID: id, BlockFragment: block.Bytes(), EndHeaders: true}))
		head := nextH2(f, id).(*http2.MetaHeadersFrame)
		if head.PseudoValue("status") != test.status || head.StreamEnded() != (test.status != "100") {
			panic(fmt.Sprintf("unexpected HTTP/2 response to %+v: %v", test, head.Fields))
		}
		if test.status != "100" {
			if nextH2(f, id).(*http2.RSTStreamFrame).ErrCode != http2.ErrCodeNo {
				panic("expected RST_STREAM(NO_ERROR) after the final response")
			}
			continue
		}
		check(f.WriteData(id, true, []byte("ok")))
		if nextH2(f, id).(*http2.MetaHeadersFrame).PseudoValue("status") != "200" {
			panic("missing final response after HTTP/2 100 Continue")
		}
		body := nextH2(f, id).(*http2.DataFrame)
		if !body.StreamEnded() || string(body.Data()) != "ok" {
			panic("incomplete HTTP/2 upload after 100 Continue")
		}
	}
	check(f.WriteGoAway(0, http2.ErrCodeNo, nil))
	fmt.Printf("%d HTTP/2 open upload checks passed (continue, early rejection, CONNECT and reuse)\n", len(expectations))
}

func expectH3Status(st *quic.Stream, expected string) {
	reader := quicvarint.NewReader(st)
	kind, err := quicvarint.Read(reader)
	check(err)
	length, err := quicvarint.Read(reader)
	check(err)
	if kind != 1 || length > 65536 {
		panic("expected HTTP/3 HEADERS")
	}
	block := make([]byte, length)
	_, err = io.ReadFull(reader, block)
	check(err)
	next := qpack.NewDecoder().Decode(block)
	status, err := next()
	check(err)
	if status.Name != ":status" || status.Value != expected {
		panic(fmt.Sprintf("expected HTTP/3 %s, got %+v", expected, status))
	}
}

func checkH3Expectations(addr string, cfg *tls.Config) {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	c := connect(ctx, addr, cfg)
	defer c.CloseWithError(0x100, "")
	writeControl(ctx, c, []byte{0, 4, 0})
	deadline, _ := ctx.Deadline()
	for _, test := range expectations {
		st, err := c.OpenStreamSync(ctx)
		check(err)
		check(st.SetDeadline(deadline))
		var block bytes.Buffer
		enc := qpack.NewEncoder(&block)
		for _, h := range test.fields(addr) {
			check(enc.WriteField(qpack.HeaderField{Name: h.name, Value: h.value}))
		}
		check(enc.Close())
		head := quicvarint.Append([]byte{1}, uint64(block.Len()))
		_, err = st.Write(append(head, block.Bytes()...))
		check(err)
		expectH3Status(st, test.status)
		if test.status != "100" {
			body, err := io.ReadAll(st)
			check(err)
			select {
			case <-ctx.Done():
				panic("missing STOP_SENDING after HTTP/3 rejection")
			case <-st.Context().Done():
				var stop *quic.StreamError
				if len(body) != 0 || !errors.As(context.Cause(st.Context()), &stop) || !stop.Remote || stop.ErrorCode != 0x100 {
					panic("expected STOP_SENDING(H3_NO_ERROR) and no response body")
				}
			}
			continue
		}
		data := []byte{0, 2, 'o', 'k'}
		_, err = st.Write(data)
		check(err)
		check(st.Close())
		expectH3Status(st, "200")
		body, err := io.ReadAll(st)
		check(err)
		if !bytes.Equal(body, data) {
			panic("incomplete HTTP/3 upload after 100 Continue")
		}
	}
	fmt.Printf("%d HTTP/3 open upload checks passed (continue, early rejection, CONNECT and reuse)\n", len(expectations))
}
