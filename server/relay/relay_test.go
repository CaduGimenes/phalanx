package relay

import (
	"io"
	"log/slog"
	"net/netip"
	"reflect"
	"testing"
	"time"

	"phalanx/server/protocol"
)

var (
	addrA  = netip.MustParseAddrPort("10.0.0.1:5000")
	addrA2 = netip.MustParseAddrPort("10.0.0.1:6123") // A after a NAT rebinding
	addrB  = netip.MustParseAddrPort("10.0.0.2:5000")
	addrB2 = netip.MustParseAddrPort("10.0.9.9:7000")
	addrC  = netip.MustParseAddrPort("10.0.0.3:5000")
	t0     = time.Unix(1000, 0)

	// Tokens the test servers hand out, in join order.
	tokA = protocol.Token{1}
	tokB = protocol.Token{2}
	tokC = protocol.Token{3}

	build  = protocol.BuildID{0xb1}
	saveH  = protocol.SaveHash{0x5a, 31: 0xa5}
	noSave = protocol.SaveHash{}
)

func quiet() *slog.Logger { return slog.New(slog.NewTextHandler(io.Discard, nil)) }

// newServerCfg returns a server whose tokens are 1, 2, 3, ... in the first byte.
func newServerCfg(cfg Config) *Server {
	cfg.Logger = quiet()
	s := New(cfg)
	var n byte
	s.newTok = func() (protocol.Token, error) {
		n++
		return protocol.Token{n}, nil
	}
	return s
}

func newServer() *Server { return newServerCfg(Config{}) }

type msg struct {
	to netip.AddrPort
	p  protocol.Packet
}

func decode(t *testing.T, outs []Out) []msg {
	t.Helper()
	var m []msg
	for _, o := range outs {
		p, err := protocol.Decode(o.Data)
		if err != nil {
			t.Fatalf("server sent undecodable packet: %v", err)
		}
		m = append(m, msg{o.To, p})
	}
	return m
}

func send(t *testing.T, s *Server, from netip.AddrPort, p protocol.Packet, now time.Time) []msg {
	t.Helper()
	return decode(t, s.Handle(from, protocol.Encode(p), now))
}

func expect(t *testing.T, got []msg, want ...msg) {
	t.Helper()
	if len(got) != len(want) {
		t.Fatalf("got %d packets %+v, want %d %+v", len(got), got, len(want), want)
	}
	for i := range got {
		if got[i].to != want[i].to || !reflect.DeepEqual(got[i].p, want[i].p) {
			t.Fatalf("packet %d:\n got %v %#v\nwant %v %#v", i, got[i].to, got[i].p, want[i].to, want[i].p)
		}
	}
}

func st(slot, players, flags uint8, tok protocol.Token) protocol.State {
	return protocol.State{Slot: slot, Players: players, InputDelay: protocol.InputDelay, Flags: flags, Token: tok}
}

func rej(r uint8) protocol.Reject { return protocol.Reject{Reason: r} }

func join(room string) protocol.Join { return protocol.Join{Build: build, Room: room} }

// joined returns a server with A (slot 0, tokA) and B (slot 1, tokB) in room "r".
func joined(t *testing.T) *Server {
	s := newServer()
	send(t, s, addrA, join("r"), t0)
	send(t, s, addrB, join("r"), t0)
	return s
}

// started returns joined(t) after both sent READY for a new game.
func started(t *testing.T) *Server {
	s := joined(t)
	send(t, s, addrA, protocol.Ready{Token: tokA}, t0)
	expect(t, send(t, s, addrB, protocol.Ready{Token: tokB}, t0),
		msg{addrA, protocol.Start{}}, msg{addrB, protocol.Start{}})
	return s
}

func TestJoin(t *testing.T) {
	s := newServer()
	expect(t, send(t, s, addrA, join("r"), t0), msg{addrA, st(0, 1, 0, tokA)})
	// A repeated JOIN (the answer was lost) is answered again, same token.
	expect(t, send(t, s, addrA, join("r"), t0), msg{addrA, st(0, 1, 0, tokA)})
	expect(t, send(t, s, addrA, protocol.Ping{Token: tokA}, t0), msg{addrA, st(0, 1, 0, tokA)})
	expect(t, send(t, s, addrB, join("r"), t0), msg{addrA, st(0, 2, 0, tokA)}, msg{addrB, st(1, 2, 0, tokB)})
	expect(t, send(t, s, addrB, join("r"), t0), msg{addrB, st(1, 2, 0, tokB)})
	if s.Rooms() != 1 {
		t.Fatalf("rooms = %d", s.Rooms())
	}
}

func TestRandomTokens(t *testing.T) {
	s := New(Config{Logger: quiet()})
	a := send(t, s, addrA, join("r"), t0)[0].p.(protocol.State).Token
	b := send(t, s, addrB, join("r"), t0)[1].p.(protocol.State).Token
	if a == b || a == (protocol.Token{}) || b == (protocol.Token{}) {
		t.Fatalf("tokens %x %x", a, b)
	}
}

func TestJoinRejects(t *testing.T) {
	s := joined(t)
	expect(t, send(t, s, addrC, join("r"), t0), msg{addrC, rej(protocol.RejectFull)})
	expect(t, send(t, s, addrC, join("bad name"), t0), msg{addrC, rej(protocol.RejectBadName)})
	expect(t, send(t, s, addrA, join("other"), t0), msg{addrA, rej(protocol.RejectOtherRoom)})

	small := newServerCfg(Config{MaxRooms: 1})
	send(t, small, addrA, join("one"), t0)
	expect(t, send(t, small, addrB, join("two"), t0), msg{addrB, rej(protocol.RejectServerFull)})
}

func TestBuildMismatch(t *testing.T) {
	s := newServer()
	send(t, s, addrA, join("r"), t0)
	other := protocol.Join{Build: protocol.BuildID{0xb2}, Room: "r"}
	expect(t, send(t, s, addrB, other, t0), msg{addrB, rej(protocol.RejectBuild)})
	// The room is unchanged; the right build still gets in.
	expect(t, send(t, s, addrC, join("r"), t0), msg{addrA, st(0, 2, 0, tokA)}, msg{addrC, st(1, 2, 0, tokB)})
}

func TestVersion(t *testing.T) {
	s := joined(t)
	// A version 1 packet (PING had no body then) gets REJECT version.
	v1 := []byte{'P', 'H', 'L', 'X', 1, protocol.TypePing}
	expect(t, decode(t, s.Handle(addrC, v1, t0)), msg{addrC, rej(protocol.RejectVersion)})
	b := protocol.Encode(protocol.Ping{Token: tokA})
	b[0] = 'Z' // bad magic: dropped silently
	expect(t, decode(t, s.Handle(addrA, b, t0)))
}

func TestUnknownToken(t *testing.T) {
	s := joined(t)
	bad := tokC
	for _, p := range []protocol.Packet{
		protocol.Ping{Token: bad},
		protocol.Input{Token: bad, Ack: 3, First: 3},
		protocol.Leave{Token: bad},
		protocol.Ready{Token: bad},
		protocol.SaveBegin{Token: bad, Size: 1},
		protocol.SaveChunk{Token: bad, Data: []byte{1}},
		protocol.SaveAck{Token: bad},
	} {
		// Even from a player's own address: the token decides.
		expect(t, send(t, s, addrA, p, t0), msg{addrA, rej(protocol.RejectSession)})
	}
	if s.Rooms() != 1 {
		t.Fatal("room changed")
	}
}

// The relay knows a player by token: a packet with A's token from a new
// address moves A there.
func TestNATRebinding(t *testing.T) {
	s := started(t)
	send(t, s, addrA, protocol.Input{Token: tokA, Ack: 3, First: 3, Blobs: blobs(0, 3, 2)}, t0)
	expect(t, send(t, s, addrA2, protocol.Input{Token: tokA, Ack: 3, First: 3, Blobs: blobs(0, 3, 3)}, t0),
		msg{addrA2, inputs(6, 3, nil)}, msg{addrB, inputs(3, 3, nil)})
	expect(t, send(t, s, addrB, protocol.Input{Token: tokB, Ack: 3, First: 3, Blobs: blobs(1, 3, 1)}, t0),
		msg{addrA2, inputs(6, 3, pairs(3, 1))}, msg{addrB, inputs(4, 3, pairs(3, 1))})
	// A repeated JOIN from the new address finds A; the old address is free.
	expect(t, send(t, s, addrA2, join("r"), t0), msg{addrA2, st(0, 2, protocol.StateStarted, tokA)})
	expect(t, send(t, s, addrA, join("r"), t0), msg{addrA, rej(protocol.RejectFull)})
}

func blob(slot int, f uint32) protocol.Blob {
	var b protocol.Blob
	b[0], b[1] = byte(slot), byte(f)
	return b
}

func blobs(slot int, first, n uint32) []protocol.Blob {
	var r []protocol.Blob
	for f := first; f < first+n; f++ {
		r = append(r, blob(slot, f))
	}
	return r
}

func pairs(first, n uint32) []protocol.FramePair {
	var r []protocol.FramePair
	for f := first; f < first+n; f++ {
		r = append(r, protocol.FramePair{blob(0, f), blob(1, f)})
	}
	return r
}

func inputs(ack, first uint32, fr []protocol.FramePair) protocol.Inputs {
	return protocol.Inputs{Ack: ack, First: first, Frames: fr}
}

func TestStartOrdering(t *testing.T) {
	s := newServer()
	send(t, s, addrA, join("r"), t0)
	// READY alone does nothing; INPUT before START is ignored (answered with STATE).
	expect(t, send(t, s, addrA, protocol.Ready{Token: tokA}, t0))
	expect(t, send(t, s, addrA, protocol.Input{Token: tokA, Ack: 3, First: 3, Blobs: blobs(0, 3, 2)}, t0),
		msg{addrA, st(0, 1, 0, tokA)})
	send(t, s, addrB, join("r"), t0)
	expect(t, send(t, s, addrB, protocol.Input{Token: tokB, Ack: 3, First: 3, Blobs: blobs(1, 3, 2)}, t0),
		msg{addrB, st(1, 2, 0, tokB)})
	// Different save hashes: no START.
	expect(t, send(t, s, addrB, protocol.Ready{Token: tokB, Save: saveH}, t0))
	// Agreeing on a save that was never transferred: no START either.
	expect(t, send(t, s, addrA, protocol.Ready{Token: tokA, Save: saveH}, t0))
	// The latest READY counts: both agree on a new game.
	send(t, s, addrA, protocol.Ready{Token: tokA}, t0)
	expect(t, send(t, s, addrB, protocol.Ready{Token: tokB}, t0),
		msg{addrA, protocol.Start{}}, msg{addrB, protocol.Start{}})
	// A lost START is answered again; the input buffers start empty.
	expect(t, send(t, s, addrA, protocol.Ready{Token: tokA, Save: saveH}, t0), msg{addrA, protocol.Start{}})
	expect(t, send(t, s, addrA, protocol.Ping{Token: tokA}, t0), msg{addrA, st(0, 2, protocol.StateStarted, tokA)})
	if n := len(s.players[tokA].inputs); n != 0 {
		t.Fatalf("%d inputs held from before START", n)
	}
}

func TestSaveForwarding(t *testing.T) {
	s := newServerCfg(Config{MaxSave: 3000})
	send(t, s, addrA, join("r"), t0)
	begin := protocol.SaveBegin{Token: tokA, Size: 2000, Hash: saveH}
	// No guest yet: nothing to forward; the host repeats.
	expect(t, send(t, s, addrA, begin, t0))
	send(t, s, addrB, join("r"), t0)
	expect(t, send(t, s, addrA, protocol.SaveBegin{Token: tokA, Size: 3001, Hash: saveH}, t0), msg{addrA, rej(protocol.RejectSaveSize)})
	expect(t, send(t, s, addrA, begin, t0), msg{addrB, protocol.PeerSaveBegin{Size: 2000, Hash: saveH}})
	// One save per room; only the host sends save data, only the guest acks.
	expect(t, send(t, s, addrA, protocol.SaveBegin{Token: tokA, Size: 1000, Hash: saveH}, t0))
	expect(t, send(t, s, addrB, protocol.SaveBegin{Token: tokB, Size: 2000, Hash: saveH}, t0))
	expect(t, send(t, s, addrB, protocol.SaveChunk{Token: tokB, Data: []byte{1}}, t0))
	expect(t, send(t, s, addrA, protocol.SaveAck{Token: tokA, Next: 5}, t0))
	// Chunks inside the save are forwarded as they are; outside, dropped.
	data := make([]byte, 1000)
	data[0] = 7
	expect(t, send(t, s, addrA, protocol.SaveChunk{Token: tokA, Offset: 1000, Data: data}, t0),
		msg{addrB, protocol.PeerSaveChunk{Offset: 1000, Data: data}})
	expect(t, send(t, s, addrA, protocol.SaveChunk{Token: tokA, Offset: 1001, Data: data}, t0))
	// The guest's acks go to the host, clamped to the size.
	expect(t, send(t, s, addrB, protocol.SaveAck{Token: tokB, Next: 1000}, t0), msg{addrA, protocol.PeerSaveAck{Next: 1000}})
	// Both ready with the save, but it is not all delivered: no START.
	send(t, s, addrA, protocol.Ready{Token: tokA, Save: saveH}, t0)
	expect(t, send(t, s, addrB, protocol.Ready{Token: tokB, Save: saveH}, t0))
	expect(t, send(t, s, addrB, protocol.SaveAck{Token: tokB, Next: 9999}, t0), msg{addrA, protocol.PeerSaveAck{Next: 2000}})
	expect(t, send(t, s, addrB, protocol.Ready{Token: tokB, Save: saveH}, t0),
		msg{addrA, protocol.Start{Save: saveH}}, msg{addrB, protocol.Start{Save: saveH}})
	// After START the save packets are ignored.
	expect(t, send(t, s, addrA, begin, t0))
	expect(t, send(t, s, addrA, protocol.SaveChunk{Token: tokA, Data: data}, t0))
	expect(t, send(t, s, addrB, protocol.SaveAck{Token: tokB, Next: 2000}, t0))
}

// The host sent a save, then both agree on a new game anyway: START without it.
func TestStartIgnoringSave(t *testing.T) {
	s := joined(t)
	send(t, s, addrA, protocol.SaveBegin{Token: tokA, Size: 10, Hash: saveH}, t0)
	send(t, s, addrA, protocol.Ready{Token: tokA}, t0)
	expect(t, send(t, s, addrB, protocol.Ready{Token: tokB, Save: noSave}, t0),
		msg{addrA, protocol.Start{}}, msg{addrB, protocol.Start{}})
}

func TestRedundancyAndAck(t *testing.T) {
	s := started(t)
	in := func(tok protocol.Token, ack, first uint32, b []protocol.Blob) protocol.Input {
		return protocol.Input{Token: tok, Ack: ack, First: first, Blobs: b}
	}
	// A sends frames 3..5: nothing complete yet; each side gets its ack.
	expect(t, send(t, s, addrA, in(tokA, 3, 3, blobs(0, 3, 3)), t0),
		msg{addrA, inputs(6, 3, nil)}, msg{addrB, inputs(3, 3, nil)})
	// B sends 3..4: frames 3 and 4 are complete and go to both.
	expect(t, send(t, s, addrB, in(tokB, 3, 3, blobs(1, 3, 2)), t0),
		msg{addrA, inputs(6, 3, pairs(3, 2))}, msg{addrB, inputs(5, 3, pairs(3, 2))})
	// A did not see that packet: it repeats 3..5 and adds 6..7. Duplicates are
	// ignored, the unacknowledged frames are sent again.
	expect(t, send(t, s, addrA, in(tokA, 3, 3, blobs(0, 3, 5)), t0),
		msg{addrA, inputs(8, 3, pairs(3, 2))}, msg{addrB, inputs(5, 3, pairs(3, 2))})
	// A acknowledges up to 5: its window now starts at 5 (nothing complete there yet).
	expect(t, send(t, s, addrA, in(tokA, 5, 8, nil), t0),
		msg{addrA, inputs(8, 5, nil)}, msg{addrB, inputs(5, 3, pairs(3, 2))})
	// B lost a packet carrying 5..6; its next one has 7 only: a gap, held but not complete.
	expect(t, send(t, s, addrB, in(tokB, 5, 7, blobs(1, 7, 1)), t0),
		msg{addrA, inputs(8, 5, nil)}, msg{addrB, inputs(5, 5, nil)})
	// B's redundant window fills the gap: 5..7 complete.
	expect(t, send(t, s, addrB, in(tokB, 5, 5, blobs(1, 5, 3)), t0),
		msg{addrA, inputs(8, 5, pairs(5, 3))}, msg{addrB, inputs(8, 5, pairs(5, 3))})
	// An ack beyond what is complete is clamped.
	send(t, s, addrA, in(tokA, 100, 8, nil), t0)
	if a := s.players[tokA].ack; a != 8 {
		t.Fatalf("A ack = %d, want 8", a)
	}
	// Frames both players acknowledged are dropped.
	send(t, s, addrB, in(tokB, 8, 8, nil), t0)
	r := s.rooms["r"]
	if r.pruned != 8 || len(r.p[0].inputs) != 0 || len(r.p[1].inputs) != 0 {
		t.Fatalf("pruned=%d, held %d/%d", r.pruned, len(r.p[0].inputs), len(r.p[1].inputs))
	}
}

func TestWindowLimit(t *testing.T) {
	s := started(t)
	send(t, s, addrA, protocol.Input{Token: tokA, Ack: 3, First: 3, Blobs: blobs(0, 3, 16)}, t0)
	send(t, s, addrA, protocol.Input{Token: tokA, Ack: 3, First: 19, Blobs: blobs(0, 19, 4)}, t0)
	send(t, s, addrB, protocol.Input{Token: tokB, Ack: 3, First: 3, Blobs: blobs(1, 3, 16)}, t0)
	m := send(t, s, addrB, protocol.Input{Token: tokB, Ack: 3, First: 19, Blobs: blobs(1, 19, 4)}, t0)
	// 20 frames are complete, but one packet carries the oldest 16.
	expect(t, m, msg{addrA, inputs(23, 3, pairs(3, 16))}, msg{addrB, inputs(23, 3, pairs(3, 16))})
	m = send(t, s, addrA, protocol.Input{Token: tokA, Ack: 19, First: 23}, t0)
	expect(t, m, msg{addrA, inputs(23, 19, pairs(19, 4))}, msg{addrB, inputs(23, 3, pairs(3, 16))})
}

func TestBufferBound(t *testing.T) {
	s := newServerCfg(Config{MaxBuffered: 8})
	send(t, s, addrA, join("r"), t0)
	send(t, s, addrB, join("r"), t0)
	send(t, s, addrA, protocol.Ready{Token: tokA}, t0)
	send(t, s, addrB, protocol.Ready{Token: tokB}, t0)
	// Frames at or beyond the slowest ack (3) + 8 are refused.
	send(t, s, addrA, protocol.Input{Token: tokA, Ack: 3, First: 3, Blobs: blobs(0, 3, 10)}, t0)
	if n := s.players[tokA].recvNext; n != 11 {
		t.Fatalf("recvNext = %d, want 11", n)
	}
}

func at(d time.Duration) time.Time { return t0.Add(d) }

// B goes silent, comes back within the grace period from another address,
// and play resumes from its acknowledgement with no frame lost.
func TestTimeoutGraceRejoin(t *testing.T) {
	s := started(t)
	send(t, s, addrA, protocol.Input{Token: tokA, Ack: 3, First: 3, Blobs: blobs(0, 3, 4)}, t0)
	// B's frames 3..5 arrive, but every INPUTS to B is lost: B's ack stays 3.
	send(t, s, addrB, protocol.Input{Token: tokB, Ack: 3, First: 3, Blobs: blobs(1, 3, 3)}, t0)
	send(t, s, addrA, protocol.Ping{Token: tokA}, at(3*time.Second))
	expect(t, decode(t, s.Tick(at(4900*time.Millisecond))))
	// Timeout: B's slot is held; A hears about it.
	expect(t, decode(t, s.Tick(at(5*time.Second))), msg{addrA, protocol.PeerWaiting{Slot: 1, Remaining: 10000}})
	expect(t, send(t, s, addrA, protocol.Ping{Token: tokA}, at(5500*time.Millisecond)),
		msg{addrA, st(0, 2, protocol.StateStarted|protocol.StatePeerAway, tokA)})
	expect(t, decode(t, s.Tick(at(5500*time.Millisecond))))
	expect(t, decode(t, s.Tick(at(6*time.Second))), msg{addrA, protocol.PeerWaiting{Slot: 1, Remaining: 9000}})
	// A keeps playing what it can: only A gets INPUTS while B is away.
	expect(t, send(t, s, addrA, protocol.Input{Token: tokA, Ack: 6, First: 3, Blobs: blobs(0, 3, 4)}, at(7*time.Second)),
		msg{addrA, inputs(7, 6, nil)})
	if s.Rooms() != 1 {
		t.Fatal("room closed during the grace period")
	}
	// B returns at 14.9 s from a new address with its token and its window.
	got := send(t, s, addrB2, protocol.Input{Token: tokB, Ack: 3, First: 6, Blobs: blobs(1, 6, 1)}, at(14900*time.Millisecond))
	expect(t, got,
		msg{addrA, st(0, 2, protocol.StateStarted, tokA)},
		msg{addrB2, st(1, 2, protocol.StateStarted, tokB)},
		msg{addrA, inputs(7, 6, pairs(6, 1))},
		msg{addrB2, inputs(7, 3, pairs(3, 4))}) // from B's ack: frames 3..6, none lost
	send(t, s, addrA, protocol.Ping{Token: tokA}, at(15*time.Second))
	expect(t, decode(t, s.Tick(at(16*time.Second))))
	if s.Rooms() != 1 {
		t.Fatal("room closed after the rejoin")
	}
}

func TestGraceExpiry(t *testing.T) {
	s := started(t)
	for d := time.Second; d < 15*time.Second; d += time.Second {
		send(t, s, addrA, protocol.Ping{Token: tokA}, at(d))
	}
	s.Tick(at(5 * time.Second))
	expect(t, decode(t, s.Tick(at(14999*time.Millisecond))), msg{addrA, protocol.PeerWaiting{Slot: 1, Remaining: 1}})
	expect(t, decode(t, s.Tick(at(15*time.Second))), msg{addrA, protocol.Closed{Reason: protocol.ClosedPeerTimeout}})
	if s.Rooms() != 0 || len(s.players) != 0 || len(s.addrs) != 0 {
		t.Fatalf("rooms=%d players=%d addrs=%d after the grace period", s.Rooms(), len(s.players), len(s.addrs))
	}
	expect(t, send(t, s, addrB, protocol.Ping{Token: tokB}, at(16*time.Second)), msg{addrB, rej(protocol.RejectSession)})
	// The name is free again.
	expect(t, send(t, s, addrC, join("r"), at(16*time.Second)), msg{addrC, st(0, 1, 0, tokC)})
}

func TestGraceFlag(t *testing.T) {
	s := newServerCfg(Config{Timeout: time.Second, Grace: 2 * time.Second})
	send(t, s, addrA, join("r"), t0)
	send(t, s, addrB, join("r"), t0)
	send(t, s, addrA, protocol.Ping{Token: tokA}, at(2*time.Second))
	expect(t, decode(t, s.Tick(at(time.Second))), msg{addrA, protocol.PeerWaiting{Slot: 1, Remaining: 2000}})
	expect(t, decode(t, s.Tick(at(3*time.Second))), msg{addrA, protocol.Closed{Reason: protocol.ClosedPeerTimeout}})
}

func TestTimeoutWaiting(t *testing.T) {
	s := newServer()
	send(t, s, addrA, join("r"), t0)
	expect(t, decode(t, s.Tick(at(5*time.Second))))
	if s.Rooms() != 1 {
		t.Fatal("waiting room removed before its grace period ended")
	}
	expect(t, decode(t, s.Tick(at(15*time.Second))))
	if s.Rooms() != 0 {
		t.Fatal("waiting room not removed")
	}
}

func TestLeave(t *testing.T) {
	s := joined(t)
	expect(t, send(t, s, addrA, protocol.Leave{Token: tokA}, t0), msg{addrB, protocol.Closed{Reason: protocol.ClosedPeerLeft}})
	if s.Rooms() != 0 || len(s.players) != 0 || len(s.addrs) != 0 {
		t.Fatal("room not removed")
	}
	expect(t, send(t, s, addrA, protocol.Leave{Token: tokA}, t0), msg{addrA, rej(protocol.RejectSession)})
}

func hashed(tok protocol.Token, frame uint32, h uint64) protocol.Input {
	return protocol.Input{Token: tok, Ack: 3, First: 3, HasHash: true, HashFrame: frame, Hash: h}
}

func TestDesync(t *testing.T) {
	s := started(t)
	only := func(m []msg) []msg { // keep the DESYNC packets
		var r []msg
		for _, x := range m {
			if _, ok := x.p.(protocol.Desync); ok {
				r = append(r, x)
			}
		}
		return r
	}
	// Equal hashes: nothing.
	expect(t, only(send(t, s, addrA, hashed(tokA, 10, 77), t0)))
	expect(t, only(send(t, s, addrB, hashed(tokB, 10, 77), t0)))
	// B reports first this time; they differ.
	expect(t, only(send(t, s, addrB, hashed(tokB, 11, 5), t0)))
	d := protocol.Desync{Frame: 11, Hash: [2]uint64{6, 5}}
	expect(t, only(send(t, s, addrA, hashed(tokA, 11, 6), t0)), msg{addrA, d}, msg{addrB, d})
	// Later differences are not reported again; the first is repeated each second.
	send(t, s, addrA, hashed(tokA, 12, 1), t0)
	expect(t, only(send(t, s, addrB, hashed(tokB, 12, 2), t0)))
	expect(t, decode(t, s.Tick(at(500*time.Millisecond))))
	send(t, s, addrA, protocol.Ping{Token: tokA}, at(time.Second))
	send(t, s, addrB, protocol.Ping{Token: tokB}, at(time.Second))
	expect(t, decode(t, s.Tick(at(time.Second))), msg{addrA, d}, msg{addrB, d})
}
