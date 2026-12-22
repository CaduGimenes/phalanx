package relay

import (
	"context"
	"errors"
	"net"
	"os"
	"time"
)

// TickInterval is how often Serve calls Tick.
const TickInterval = 100 * time.Millisecond

// Serve runs s on conn until ctx is cancelled (then it returns nil) or the
// socket fails. One goroutine does all the work, so s needs no locking.
func Serve(ctx context.Context, conn *net.UDPConn, s *Server) error {
	stop := context.AfterFunc(ctx, func() { conn.SetReadDeadline(time.Unix(1, 0)) })
	defer stop()
	buf := make([]byte, 2048)
	lastTick := time.Now()
	send := func(o []Out) {
		for _, d := range o {
			if _, err := conn.WriteToUDPAddrPort(d.Data, d.To); err != nil {
				s.log.Debug("send failed", "to", d.To, "err", err)
			}
		}
	}
	for {
		if ctx.Err() != nil {
			return nil
		}
		conn.SetReadDeadline(time.Now().Add(TickInterval))
		n, from, err := conn.ReadFromUDPAddrPort(buf)
		now := time.Now()
		switch {
		case err == nil:
			send(s.Handle(from, buf[:n], now))
		case errors.Is(err, os.ErrDeadlineExceeded):
		default:
			if ctx.Err() != nil {
				return nil
			}
			if errors.Is(err, net.ErrClosed) {
				return err
			}
			// ICMP port unreachable from a client that went away shows up as a
			// read error on some systems: not fatal.
			s.log.Debug("read error", "err", err)
		}
		if now.Sub(lastTick) >= TickInterval {
			lastTick = now
			send(s.Tick(now))
		}
	}
}
