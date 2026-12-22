// Package fakeclient is a test client of the lockstep relay. It plays the
// part the C client in the runtime will play: it joins a room, transfers a
// synthetic save from the host to the guest, sends READY until START, samples a
// (synthetic) input every frame, sends it InputDelay frames ahead with the
// redundant window, advances a frame only when both players' inputs for it
// have arrived, and reports a state hash. It can drop packets on purpose to
// exercise the redundancy, and it checks that every frame's inputs arrive
// complete and in order.
package fakeclient

import (
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"hash/fnv"
	"math/rand"
	"net"
	"time"

	"phalanx/server/protocol"
)

// Options configure one client.
type Options struct {
	Server string  // relay address, host:port
	Room   string  // room name
	Frames uint32  // simulate frames 0 .. Frames-1, then return
	Loss   float64 // probability of dropping each packet sent and each packet received (0..1)
	Seed   int64   // seed of the loss pattern
	Build  protocol.BuildID
	// SaveSize, if not zero, makes the host send a save of that many bytes
	// (SaveData(SaveSize)) before frame 0; the guest checks it arrives intact.
	SaveSize int
	Step     time.Duration // time per simulated frame (default 1 ms; the real game uses 1/60 s)
	// CorruptHashAt, if not zero, flips the state hash from that frame on, to
	// provoke a DESYNC report.
	CorruptHashAt uint32
}

// Result is what one client saw.
type Result struct {
	Slot      int
	Simulated uint32            // frames simulated
	Desync    *protocol.Desync  // first DESYNC received, if any
	Sent      int               // packets sent (not dropped)
	Dropped   int               // packets dropped on purpose, both directions
	Save      protocol.SaveHash // the save hash START carried (zero: new game)
	SaveBytes int               // save bytes the guest received and verified (host: sent)
}

// ExpectedBlob is the synthetic input of a player at a frame: both clients
// compute it, so each can check what the relay delivered.
func ExpectedBlob(slot int, frame uint32) protocol.Blob {
	var b protocol.Blob
	if frame < protocol.FirstFrame {
		return b // neutral input before the first real frame
	}
	binary.LittleEndian.PutUint32(b[0:], frame)
	b[4] = byte(slot)
	for i := 5; i < protocol.BlobSize; i++ {
		b[i] = byte(uint32(i)*31 + frame*7 + uint32(slot)*101)
	}
	return b
}

// Run plays one client until it has simulated opts.Frames frames and the
// relay has acknowledged all of its inputs, or until ctx ends.
func Run(ctx context.Context, opts Options) (Result, error) {
	if opts.Step == 0 {
		opts.Step = time.Millisecond
	}
	var res Result
	raddr, err := net.ResolveUDPAddr("udp", opts.Server)
	if err != nil {
		return res, err
	}
	conn, err := net.DialUDP("udp", nil, raddr)
	if err != nil {
		return res, err
	}
	defer conn.Close()
	stop := context.AfterFunc(ctx, func() { conn.Close() })
	defer stop()

	rng := rand.New(rand.NewSource(opts.Seed))
	drop := func() bool { return opts.Loss > 0 && rng.Float64() < opts.Loss }
	send := func(p protocol.Packet) {
		if drop() {
			res.Dropped++
			return
		}
		res.Sent++
		conn.Write(protocol.Encode(p))
	}

	// Reader goroutine: decoded packets go to the main loop.
	pkts := make(chan protocol.Packet, 256)
	done := make(chan struct{})
	defer close(done)
	go func() {
		buf := make([]byte, 2048)
		for {
			n, err := conn.Read(buf)
			if err != nil {
				if errors.Is(err, net.ErrClosed) {
					close(pkts)
					return
				}
				continue // e.g. ICMP unreachable before the relay is up
			}
			if p, err := protocol.Decode(buf[:n]); err == nil {
				select {
				case pkts <- p:
				case <-done:
					return
				}
			}
		}
	}()

	// Join until the room has two players.
	slot := -1
	var tok protocol.Token
	tick := time.NewTicker(opts.Step)
	defer tick.Stop()
	nextJoin := time.Time{}
	for slot < 0 {
		if now := time.Now(); now.After(nextJoin) {
			send(protocol.Join{Build: opts.Build, Room: opts.Room})
			nextJoin = now.Add(50 * time.Millisecond)
		}
		select {
		case <-ctx.Done():
			return res, ctx.Err()
		case p, ok := <-pkts:
			if !ok {
				return res, ctx.Err()
			}
			if drop() {
				res.Dropped++
				continue
			}
			switch m := p.(type) {
			case protocol.State:
				if m.InputDelay != protocol.InputDelay {
					return res, fmt.Errorf("relay input delay %d, want %d", m.InputDelay, protocol.InputDelay)
				}
				if m.Players == 2 {
					slot, tok = int(m.Slot), m.Token
				}
			case protocol.Reject:
				return res, fmt.Errorf("rejected: reason %d", m.Reason)
			}
		case <-tick.C:
		}
	}
	res.Slot = slot

	// Before frame 0: the host sends its save, then both send READY until
	// START arrives.
	if err := prestart(ctx, opts, slot, tok, pkts, tick.C, send, drop, &res); err != nil {
		return res, err
	}

	// Lockstep.
	var (
		sim        uint32                            // next frame to simulate
		nextSample = uint32(protocol.FirstFrame)     // next own frame to sample
		mine       = map[uint32]protocol.Blob{}      // own inputs not yet acknowledged
		serverAck  = uint32(protocol.FirstFrame)     // relay holds own inputs below this
		recv       = map[uint32]protocol.FramePair{} // frames received, not yet simulated
		recvNext   = uint32(protocol.FirstFrame)     // both inputs held for every frame below this
		state      = fnv.New64a()                    // stand-in for the game state
		hash       uint64
	)
	for {
		// Drain what arrived.
	drain:
		for {
			select {
			case p, ok := <-pkts:
				if !ok {
					return res, ctx.Err()
				}
				if drop() {
					res.Dropped++
					continue
				}
				switch m := p.(type) {
				case protocol.Inputs:
					for ; serverAck < m.Ack; serverAck++ {
						delete(mine, serverAck)
					}
					for i, fp := range m.Frames {
						if f := m.First + uint32(i); f >= recvNext {
							recv[f] = fp
						}
					}
					for {
						if _, ok := recv[recvNext]; !ok {
							break
						}
						recvNext++
					}
				case protocol.Desync:
					if res.Desync == nil {
						d := m
						res.Desync = &d
					}
				case protocol.Closed:
					return res, fmt.Errorf("room closed: reason %d", m.Reason)
				case protocol.Reject:
					return res, fmt.Errorf("rejected: reason %d", m.Reason)
				}
			default:
				break drain
			}
		}

		if sim >= opts.Frames && serverAck >= opts.Frames {
			res.Simulated = sim
			return res, nil
		}

		// Local frame sim: sample the input that applies at sim+InputDelay.
		for nextSample <= sim+protocol.InputDelay && nextSample < opts.Frames {
			mine[nextSample] = ExpectedBlob(slot, nextSample)
			nextSample++
		}
		// Simulate frame sim once both inputs are known.
		if sim < opts.Frames && (sim < protocol.FirstFrame || sim < recvNext) {
			fp := protocol.FramePair{ExpectedBlob(0, sim), ExpectedBlob(1, sim)}
			if sim >= protocol.FirstFrame {
				if recv[sim] != fp {
					return res, fmt.Errorf("slot %d: wrong inputs at frame %d", slot, sim)
				}
				delete(recv, sim)
			}
			state.Write(fp[0][:])
			state.Write(fp[1][:])
			hash = state.Sum64()
			if opts.CorruptHashAt != 0 && sim >= opts.CorruptHashAt {
				hash ^= 1
			}
			sim++
		}

		// Send the unacknowledged window, oldest first.
		in := protocol.Input{Token: tok, Ack: recvNext, First: serverAck}
		for f := serverAck; f < nextSample && len(in.Blobs) < protocol.MaxWindow; f++ {
			in.Blobs = append(in.Blobs, mine[f])
		}
		if sim > 0 {
			in.HasHash, in.HashFrame, in.Hash = true, sim-1, hash
		}
		send(in)

		select {
		case <-ctx.Done():
			return res, ctx.Err()
		case <-tick.C:
		}
	}
}
