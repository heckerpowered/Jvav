// Observe STREAMS_BLOCKED on the receiving implementation, then release
// exactly one stream. The tests do not depend on a scheduler delay.
package main

import (
	"context"
	"crypto/tls"
	"fmt"
	"net"
	"sync/atomic"
	"time"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/qlog"
	"github.com/quic-go/quic-go/qlogwriter"
)

type creditTrace struct {
	dials   atomic.Int32
	blocked chan uint64
}

func (tr *creditTrace) AddProducer() qlogwriter.Recorder { return tr }
func (tr *creditTrace) Close() error                     { return nil }

func (tr *creditTrace) RecordEvent(evt qlogwriter.Event) {
	p, ok := evt.(qlog.PacketReceived)
	if !ok {
		return
	}
	for _, frame := range p.Frames {
		if f, ok := frame.Frame.(*qlog.StreamsBlockedFrame); ok {
			select {
			case tr.blocked <- uint64(f.StreamLimit):
			default:
			}
		}
	}
}

func (tr *creditTrace) expect(ctx context.Context, n uint64) {
	for {
		select {
		case <-ctx.Done():
			panic(fmt.Sprintf("missing STREAMS_BLOCKED %d", n))
		case got := <-tr.blocked:
			if got == n {
				return
			}
			if got > n {
				panic(fmt.Sprintf("got STREAMS_BLOCKED %d before %d", got, n))
			}
		}
	}
}

func creditListener(cfg *tls.Config, maxStreams int64) (*quic.Listener, *creditTrace) {
	tr := &creditTrace{blocked: make(chan uint64, 32)}
	l, err := quic.ListenAddr("127.0.0.1:0", cfg, &quic.Config{
		MaxIncomingStreams: maxStreams, RequireStreamCreditRelease: true,
		Tracer: func(context.Context, bool, quic.ConnectionID) qlogwriter.Trace {
			tr.dials.Add(1)
			return tr
		},
	})
	check(err)
	return l, tr
}

func serveCredit(cfg *tls.Config) {
	cfg.NextProtos = []string{"h3"}
	zero, first := creditListener(cfg, -1)
	defer zero.Close()
	one, next := creditListener(cfg, 1)
	defer one.Close()
	fmt.Println(zero.Addr().(*net.UDPAddr).Port, one.Addr().(*net.UDPAddr).Port)
	ctx, cancel := context.WithTimeout(context.Background(), 25*time.Second)
	defer cancel()
	c, err := zero.Accept(ctx)
	check(err)
	defer c.CloseWithError(0x100, "")
	first.expect(ctx, 0)
	// Even a first GOAWAY with the maximum request ID stops new
	// requests, including ones still waiting for stream credit.
	writeControl(ctx, c, []byte{0, 4, 0, 7, 8, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xfc})
	reusable, err := one.Accept(ctx)
	check(err)
	defer reusable.CloseWithError(0x100, "")
	// A locally rejected request above 512 bytes must not use a stream ID.
	writeControl(ctx, reusable, []byte{0, 4, 3, 6, 0x42, 0})
	for i := 0; i < 4; i++ {
		st := requestStream(ctx, reusable)
		if st.StreamID() != quic.StreamID(4*i) {
			panic("request skipped a stream id")
		}
		_, err = st.Write([]byte{1, 3, 0, 0, 0xd9, 0, 2, 'o', 'k'})
		check(err)
		check(st.Close())
		if i < 3 {
			next.expect(ctx, uint64(i+1))
			if i == 2 {
				// A pending fourth request owns the connection even before
				// it has a stream ID. Hold credit past the 150 ms pool limit.
				select {
				case <-reusable.Context().Done():
					panic("pool expired a request waiting for MAX_STREAMS")
				case <-time.After(450 * time.Millisecond):
				}
			}
			st.ReleaseStreamCredit()
		}
	}
	select {
	case <-ctx.Done():
		panic("timed out waiting for the pool to close")
	case <-reusable.Context().Done():
	}
	if first.dials.Load() != 1 || next.dials.Load() != 1 {
		panic("parallel requests opened redundant connections")
	}
	fmt.Println("HTTP/3 zero credit, GOAWAY, field limit and four streams with delayed MAX_STREAMS passed")
}
