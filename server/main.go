// Command server is the Phalanx online co-op relay: a UDP server that pairs
// two players in a room and exchanges their controller state per frame for
// lockstep play. See docs/ONLINE.md.
package main

import (
	"context"
	"flag"
	"fmt"
	"log/slog"
	"net"
	"os"
	"os/signal"
	"syscall"
	"time"

	"phalanx/server/relay"
)

func main() {
	listen := flag.String("listen", ":27015", "UDP address to listen on")
	level := flag.String("log", "info", "log level: debug, info, warn or error")
	timeout := flag.Duration("timeout", 5*time.Second, "a player with no packets for this long enters its grace period")
	grace := flag.Duration("grace", 10*time.Second, "how long a timed-out player's slot is held for a rejoin")
	maxSave := flag.Uint("maxsave", 4<<20, "largest save a host may send, in bytes")
	flag.Parse()
	if *timeout <= 0 || *grace <= 0 || *maxSave == 0 || *maxSave > 1<<31 {
		fmt.Fprintln(os.Stderr, "-timeout and -grace must be positive, -maxsave 1..2147483648")
		os.Exit(2)
	}

	var lv slog.Level
	if err := lv.UnmarshalText([]byte(*level)); err != nil {
		fmt.Fprintln(os.Stderr, "bad -log:", err)
		os.Exit(2)
	}
	log := slog.New(slog.NewTextHandler(os.Stderr, &slog.HandlerOptions{Level: lv}))

	addr, err := net.ResolveUDPAddr("udp", *listen)
	if err != nil {
		log.Error("bad listen address", "addr", *listen, "err", err)
		os.Exit(2)
	}
	conn, err := net.ListenUDP("udp", addr)
	if err != nil {
		log.Error("listen failed", "err", err)
		os.Exit(1)
	}
	defer conn.Close()
	log.Info("relay listening", "addr", conn.LocalAddr())

	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer cancel()
	s := relay.New(relay.Config{Timeout: *timeout, Grace: *grace, MaxSave: uint32(*maxSave), Logger: log})
	if err := relay.Serve(ctx, conn, s); err != nil {
		log.Error("relay stopped", "err", err)
		os.Exit(1)
	}
	log.Info("relay stopped")
}
