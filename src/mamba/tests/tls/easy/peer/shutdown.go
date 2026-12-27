package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"fmt"
	"io"
	"time"

	"github.com/quic-go/quic-go/quicvarint"
)

func integer(r io.ByteReader) uint64 {
	n, err := quicvarint.Read(r)
	check(err)
	return n
}

func payload(r *bufio.Reader) []byte {
	n := integer(r)
	if n > 1<<20 {
		panic("unexpected frame size")
	}
	b := make([]byte, n)
	_, err := io.ReadFull(r, b)
	check(err)
	return b
}

// Trigger listener shutdown before the last handler produces its body.
// The GOAWAY boundary must include stream zero and its data must drain
// even though the initial response window is deliberately small.
func shutdown(addr string, cfg *tls.Config) {
	ctx, cancel := context.WithTimeout(context.Background(), 12*time.Second)
	defer cancel()
	c := connect(ctx, addr, cfg)
	defer c.CloseWithError(0x100, "")
	writeControl(ctx, c, []byte{0, 4, 0})
	st, err := c.OpenStreamSync(ctx)
	check(err)
	check(st.SetDeadline(time.Now().Add(10 * time.Second)))
	fields := []byte{0, 0, 0xd1, 0xd7, 0x50, 9}
	fields = append(fields, "localhost"...)
	fields = append(fields, 0x51, 6)
	fields = append(fields, "/drain"...)
	_, err = st.Write(append([]byte{1, byte(len(fields))}, fields...))
	check(err)
	check(st.Close())
	for {
		u, err := c.AcceptUniStream(ctx)
		check(err)
		check(u.SetReadDeadline(time.Now().Add(10 * time.Second)))
		r := bufio.NewReader(u)
		if integer(r) != 0 {
			continue
		}
		if integer(r) != 4 {
			panic("server did not send SETTINGS first")
		}
		payload(r)
		if integer(r) != 7 || !bytes.Equal(payload(r), []byte{4}) {
			panic("unexpected HTTP/3 GOAWAY boundary")
		}
		break
	}
	r := bufio.NewReader(st)
	if integer(r) != 1 {
		panic("missing HTTP/3 response after GOAWAY")
	}
	payload(r)
	if integer(r) != 0 || !bytes.Equal(payload(r), make([]byte, 100000)) {
		panic("response truncated after GOAWAY")
	}
	if _, err := r.ReadByte(); err != io.EOF {
		panic(fmt.Sprintf("expected FIN after response, got %v", err))
	}
	fmt.Println("HTTP/3 graceful GOAWAY with a 100000-byte in-flight response passed")
}
