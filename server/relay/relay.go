// Package relay holds the room logic of the lockstep relay. It is independent
// of the network: Handle and Tick take the current time and return the
// datagrams to send, so the logic can be tested without sockets or sleeping.
//
// The relay never simulates the game. It pairs two players in a room, forwards
// the host's save to the guest, starts frame 0 when both are ready, then
// collects each player's opaque controller blobs per frame and forwards, to
// both players, the frames for which it holds both blobs.
package relay

import (
	"crypto/rand"
	"errors"
	"log/slog"
	"net/netip"
	"time"

	"phalanx/server/protocol"
)

// Config tunes a Server. Zero fields take the defaults below.
type Config struct {
	Timeout      time.Duration // a player with no packets for this long enters its grace period (default 5 s)
	Grace        time.Duration // slot held after the timeout before the room closes (default 10 s)
	DesyncRepeat time.Duration // resend DESYNC and PEER_WAITING this often (default 1 s)
	MaxRooms     int           // refuse new rooms beyond this (default 1024)
	MaxBuffered  uint32        // frames of input kept per room beyond what both players acknowledged (default 1024)
	MaxSave      uint32        // largest save a host may send, in bytes (default 4 MiB)
	Logger       *slog.Logger  // default: slog.Default()
}

// Out is a datagram to send.
type Out struct {
	To   netip.AddrPort
	Data []byte
}

// Server is the relay state. It is not safe for concurrent use: one goroutine
// calls Handle and Tick.
type Server struct {
	cfg     Config
	log     *slog.Logger
	rooms   map[string]*room
	players map[protocol.Token]*player     // by session token
	addrs   map[netip.AddrPort]*player     // by last address, to answer a repeated JOIN
	newTok  func() (protocol.Token, error) // replaced in tests
}

type player struct {
	token     protocol.Token
	addr      netip.AddrPort
	room      *room
	slot      int
	lastSeen  time.Time
	away      bool // timed out, in the grace period
	ready     bool
	readyHash protocol.SaveHash
	recvNext  uint32 // every blob of this player below this frame is held
	ack       uint32 // the player holds both blobs of every frame below this
	inputs    map[uint32]protocol.Blob
	hashes    map[uint32]uint64
}

// transfer is the room's save transfer. The relay keeps only its size, hash
// and how far the guest acknowledged; the bytes are forwarded, not stored.
type transfer struct {
	size  uint32
	hash  protocol.SaveHash
	acked uint32 // the guest holds every byte below this
}

type room struct {
	name       string
	build      protocol.BuildID
	p          [2]*player
	save       *transfer
	started    bool
	startHash  protocol.SaveHash
	pruned     uint32 // inputs below this frame were deleted
	desync     *protocol.Desync
	desyncSent time.Time
	waitSent   time.Time // last PEER_WAITING
}

const hashKeep = 256 // frames of state hashes kept per player

// New returns an empty Server.
func New(cfg Config) *Server {
	if cfg.Timeout == 0 {
		cfg.Timeout = 5 * time.Second
	}
	if cfg.Grace == 0 {
		cfg.Grace = 10 * time.Second
	}
	if cfg.DesyncRepeat == 0 {
		cfg.DesyncRepeat = time.Second
	}
	if cfg.MaxRooms == 0 {
		cfg.MaxRooms = 1024
	}
	if cfg.MaxBuffered == 0 {
		cfg.MaxBuffered = 1024
	}
	if cfg.MaxSave == 0 {
		cfg.MaxSave = 4 << 20
	}
	if cfg.Logger == nil {
		cfg.Logger = slog.Default()
	}
	return &Server{
		cfg: cfg, log: cfg.Logger, rooms: map[string]*room{},
		players: map[protocol.Token]*player{}, addrs: map[netip.AddrPort]*player{},
		newTok: randomToken,
	}
}

func randomToken() (protocol.Token, error) {
	var t protocol.Token
	_, err := rand.Read(t[:])
	return t, err
}

// Rooms returns the number of open rooms.
func (s *Server) Rooms() int { return len(s.rooms) }

func (r *room) full() bool { return r.p[0] != nil && r.p[1] != nil }

func (r *room) count() uint8 {
	var n uint8
	for _, p := range r.p {
		if p != nil {
			n++
		}
	}
	return n
}

func (r *room) complete() uint32 { return min(r.p[0].recvNext, r.p[1].recvNext) }

// present returns the players of r that are not in their grace period.
func (r *room) present() []*player {
	var o []*player
	for _, q := range r.p {
		if q != nil && !q.away {
			o = append(o, q)
		}
	}
	return o
}

func (r *room) peer(p *player) *player { return r.p[1-p.slot] }

func out(to netip.AddrPort, p protocol.Packet) Out { return Out{To: to, Data: protocol.Encode(p)} }

func (s *Server) state(p *player) Out {
	r := p.room
	var flags uint8
	if r.started {
		flags |= protocol.StateStarted
	}
	if q := r.peer(p); q != nil && q.away {
		flags |= protocol.StatePeerAway
	}
	return out(p.addr, protocol.State{
		Slot: uint8(p.slot), Players: r.count(), InputDelay: protocol.InputDelay,
		Flags: flags, Token: p.token,
	})
}

// toPresent sends pkt to every present player of r.
func toPresent(r *room, pkt protocol.Packet) []Out {
	var o []Out
	for _, q := range r.present() {
		o = append(o, out(q.addr, pkt))
	}
	return o
}

// Handle processes one datagram received from addr at time now.
func (s *Server) Handle(from netip.AddrPort, data []byte, now time.Time) []Out {
	pkt, err := protocol.Decode(data)
	if err != nil {
		if errors.Is(err, protocol.ErrVersion) {
			s.log.Debug("version mismatch", "from", from, "err", err)
			return []Out{out(from, protocol.Reject{Reason: protocol.RejectVersion})}
		}
		s.log.Debug("dropped packet", "from", from, "err", err)
		return nil
	}
	if m, ok := pkt.(protocol.Join); ok {
		return s.join(from, m, now)
	}
	sp, ok := pkt.(protocol.Session)
	if !ok {
		s.log.Debug("unexpected packet type", "from", from, "type", pkt.Type())
		return nil
	}
	p := s.players[sp.SessionToken()]
	if p == nil {
		return []Out{out(from, protocol.Reject{Reason: protocol.RejectSession})}
	}
	if _, ok := pkt.(protocol.Leave); ok {
		s.log.Info("player left", "room", p.room.name, "slot", p.slot, "addr", from)
		return s.close(p.room, p, protocol.ClosedPeerLeft)
	}
	o := s.seen(p, from, now)
	r := p.room
	switch m := pkt.(type) {
	case protocol.Ping:
		return append(o, s.state(p))
	case protocol.Input:
		if !r.started {
			return append(o, s.state(p)) // game not started: inputs are ignored
		}
		return append(o, s.input(p, m, now)...)
	case protocol.Ready:
		return append(o, s.ready(p, m)...)
	case protocol.SaveBegin:
		return append(o, s.saveBegin(p, m)...)
	case protocol.SaveChunk:
		return append(o, s.saveChunk(p, m)...)
	case protocol.SaveAck:
		return append(o, s.saveAck(p, m)...)
	}
	return o
}

// seen records a packet from p at from: it follows an address change (NAT
// rebinding) and brings p back from its grace period, in which case both
// players get STATE.
func (s *Server) seen(p *player, from netip.AddrPort, now time.Time) []Out {
	p.lastSeen = now
	if p.addr != from {
		s.log.Info("player address changed", "room", p.room.name, "slot", p.slot, "old", p.addr, "new", from)
		if s.addrs[p.addr] == p {
			delete(s.addrs, p.addr)
		}
		p.addr = from
		s.addrs[from] = p
	}
	if !p.away {
		return nil
	}
	p.away = false
	s.log.Info("player rejoined", "room", p.room.name, "slot", p.slot, "addr", from)
	var o []Out
	for _, q := range p.room.present() {
		o = append(o, s.state(q))
	}
	return o
}

func (s *Server) join(from netip.AddrPort, m protocol.Join, now time.Time) []Out {
	name := m.Room
	if !protocol.ValidRoom(name) {
		return []Out{out(from, protocol.Reject{Reason: protocol.RejectBadName})}
	}
	if p := s.addrs[from]; p != nil {
		if p.room.name != name {
			return []Out{out(from, protocol.Reject{Reason: protocol.RejectOtherRoom})}
		}
		// Repeated JOIN (the STATE was lost): answer again, same token.
		return append(s.seen(p, from, now), s.state(p))
	}
	r := s.rooms[name]
	if r != nil && r.build != m.Build {
		return []Out{out(from, protocol.Reject{Reason: protocol.RejectBuild})}
	}
	if r != nil && r.full() {
		return []Out{out(from, protocol.Reject{Reason: protocol.RejectFull})}
	}
	if r == nil && len(s.rooms) >= s.cfg.MaxRooms {
		return []Out{out(from, protocol.Reject{Reason: protocol.RejectServerFull})}
	}
	tok, err := s.newTok()
	if err != nil || s.players[tok] != nil {
		s.log.Error("cannot draw a session token", "err", err)
		return nil // the client repeats its JOIN
	}
	if r == nil {
		r = &room{name: name, build: m.Build, pruned: protocol.FirstFrame}
		s.rooms[name] = r
		s.log.Info("room opened", "room", name)
	}
	slot := 0
	if r.p[0] != nil {
		slot = 1
	}
	p := &player{
		token: tok, addr: from, room: r, slot: slot, lastSeen: now,
		recvNext: protocol.FirstFrame, ack: protocol.FirstFrame,
		inputs: map[uint32]protocol.Blob{}, hashes: map[uint32]uint64{},
	}
	r.p[slot] = p
	s.players[tok] = p
	s.addrs[from] = p
	s.log.Info("player joined", "room", name, "slot", slot, "addr", from)
	var o []Out
	for _, q := range r.present() {
		o = append(o, s.state(q))
	}
	return o
}

func (s *Server) ready(p *player, m protocol.Ready) []Out {
	r := p.room
	if r.started {
		return []Out{out(p.addr, protocol.Start{Save: r.startHash})} // START was lost
	}
	p.ready, p.readyHash = true, m.Save
	if !r.full() || !r.p[0].ready || !r.p[1].ready || r.p[0].readyHash != r.p[1].readyHash {
		return nil
	}
	h := r.p[0].readyHash
	if h != (protocol.SaveHash{}) && (r.save == nil || r.save.hash != h || r.save.acked < r.save.size) {
		return nil // the save they agree on has not been delivered
	}
	r.started, r.startHash = true, h
	s.log.Info("game started", "room", r.name, "save", h != protocol.SaveHash{})
	return toPresent(r, protocol.Start{Save: h})
}

func (s *Server) saveBegin(p *player, m protocol.SaveBegin) []Out {
	r := p.room
	if r.started || p.slot != 0 || m.Size == 0 {
		return nil
	}
	if m.Size > s.cfg.MaxSave {
		return []Out{out(p.addr, protocol.Reject{Reason: protocol.RejectSaveSize})}
	}
	if r.save == nil {
		r.save = &transfer{size: m.Size, hash: m.Hash}
		s.log.Info("save transfer begun", "room", r.name, "size", m.Size)
	} else if r.save.size != m.Size || r.save.hash != m.Hash {
		return nil // one save per room
	}
	if g := r.p[1]; g != nil {
		return []Out{out(g.addr, protocol.PeerSaveBegin{Size: m.Size, Hash: m.Hash})}
	}
	return nil // no guest yet: the host repeats SAVE_BEGIN
}

func (s *Server) saveChunk(p *player, m protocol.SaveChunk) []Out {
	r := p.room
	if r.started || p.slot != 0 || r.save == nil || len(m.Data) == 0 ||
		uint64(m.Offset)+uint64(len(m.Data)) > uint64(r.save.size) || r.p[1] == nil {
		return nil
	}
	return []Out{out(r.p[1].addr, protocol.PeerSaveChunk{Offset: m.Offset, Data: m.Data})}
}

func (s *Server) saveAck(p *player, m protocol.SaveAck) []Out {
	r := p.room
	if r.started || p.slot != 1 || r.save == nil {
		return nil
	}
	n := min(m.Next, r.save.size)
	if n > r.save.acked {
		r.save.acked = n
		if n == r.save.size {
			s.log.Info("save transfer done", "room", r.name, "size", n)
		}
	}
	return []Out{out(r.p[0].addr, protocol.PeerSaveAck{Next: n})}
}

func (s *Server) input(p *player, m protocol.Input, now time.Time) []Out {
	r := p.room
	peer := r.peer(p)
	base := min(r.p[0].ack, r.p[1].ack)
	for i, b := range m.Blobs {
		f := m.First + uint32(i)
		if f < p.recvNext || f >= base+s.cfg.MaxBuffered {
			continue
		}
		p.inputs[f] = b
	}
	for {
		if _, ok := p.inputs[p.recvNext]; !ok {
			break
		}
		p.recvNext++
	}
	complete := r.complete()
	if m.Ack > p.ack {
		p.ack = min(m.Ack, complete)
	}
	// Both players hold every frame below base: drop them.
	base = min(r.p[0].ack, r.p[1].ack)
	for ; r.pruned < base; r.pruned++ {
		delete(r.p[0].inputs, r.pruned)
		delete(r.p[1].inputs, r.pruned)
	}

	var o []Out
	if m.HasHash {
		o = append(o, s.hash(p, peer, m.HashFrame, m.Hash, now)...)
	}
	for _, q := range r.present() {
		o = append(o, out(q.addr, s.inputsFor(q, complete)))
	}
	return o
}

// inputsFor builds the INPUTS packet for q: its acknowledgement and the oldest
// frames (up to MaxWindow) that q has not acknowledged and both blobs are held.
func (s *Server) inputsFor(q *player, complete uint32) protocol.Inputs {
	r := q.room
	pk := protocol.Inputs{Ack: q.recvNext, First: q.ack}
	if complete > q.ack {
		n := min(complete-q.ack, protocol.MaxWindow)
		pk.Frames = make([]protocol.FramePair, n)
		for i := range pk.Frames {
			f := q.ack + uint32(i)
			pk.Frames[i] = protocol.FramePair{r.p[0].inputs[f], r.p[1].inputs[f]}
		}
	}
	return pk
}

func (s *Server) hash(p, peer *player, frame uint32, h uint64, now time.Time) []Out {
	r := p.room
	if r.desync != nil {
		return nil // only the first desync is reported
	}
	if ph, ok := peer.hashes[frame]; ok {
		delete(peer.hashes, frame)
		if ph == h {
			return nil
		}
		d := protocol.Desync{Frame: frame}
		d.Hash[p.slot], d.Hash[peer.slot] = h, ph
		r.desync = &d
		r.desyncSent = now
		s.log.Warn("desync", "room", r.name, "frame", frame, "hash0", d.Hash[0], "hash1", d.Hash[1])
		return toPresent(r, d)
	}
	p.hashes[frame] = h
	if len(p.hashes) > hashKeep {
		for f := range p.hashes {
			if f+hashKeep < frame {
				delete(p.hashes, f)
			}
		}
	}
	return nil
}

// close removes room r. Every player other than by is told with a CLOSED of
// the given reason.
func (s *Server) close(r *room, by *player, reason uint8) []Out {
	var o []Out
	for _, q := range r.p {
		if q == nil {
			continue
		}
		delete(s.players, q.token)
		if s.addrs[q.addr] == q {
			delete(s.addrs, q.addr)
		}
		if q != by {
			o = append(o, out(q.addr, protocol.Closed{Reason: reason}))
		}
	}
	delete(s.rooms, r.name)
	s.log.Info("room closed", "room", r.name, "reason", reason)
	return o
}

// Tick moves players that timed out into their grace period, closes rooms
// whose grace period ran out, and repeats pending DESYNC and PEER_WAITING
// notices. Call it a few times per second.
func (s *Server) Tick(now time.Time) []Out {
	var o []Out
	limit := s.cfg.Timeout + s.cfg.Grace
rooms:
	for _, r := range s.rooms {
		notify := false
		for _, q := range r.p {
			if q == nil {
				continue
			}
			idle := now.Sub(q.lastSeen)
			if idle >= limit {
				s.log.Info("player grace period over", "room", r.name, "slot", q.slot, "addr", q.addr)
				o = append(o, s.close(r, q, protocol.ClosedPeerTimeout)...)
				continue rooms
			}
			if !q.away && idle >= s.cfg.Timeout {
				q.away = true
				notify = true
				s.log.Info("player timed out, slot held", "room", r.name, "slot", q.slot, "addr", q.addr, "grace", s.cfg.Grace)
			}
		}
		if notify || now.Sub(r.waitSent) >= s.cfg.DesyncRepeat {
			sent := false
			for _, q := range r.p {
				if q == nil || !q.away {
					continue
				}
				if peer := r.peer(q); peer != nil && !peer.away {
					rem := limit - now.Sub(q.lastSeen)
					o = append(o, out(peer.addr, protocol.PeerWaiting{Slot: uint8(q.slot), Remaining: uint32(rem.Milliseconds())}))
					sent = true
				}
			}
			if sent {
				r.waitSent = now
			}
		}
		if r.desync != nil && now.Sub(r.desyncSent) >= s.cfg.DesyncRepeat {
			r.desyncSent = now
			o = append(o, toPresent(r, *r.desync)...)
		}
	}
	return o
}
