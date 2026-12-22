// Package protocol defines the UDP packets of the Phalanx online lockstep relay.
//
// Every packet starts with a 6-byte header: the magic "PHLX", the protocol
// version and the packet type. Every client packet except JOIN carries the
// 16-byte session token right after the header. All integers are
// little-endian. The layout of each packet is documented in docs/ONLINE.md;
// this file is the reference implementation.
package protocol

import (
	"encoding/binary"
	"errors"
	"fmt"
)

// Protocol constants.
const (
	Version     = 2  // protocol version carried in every packet
	HeaderSize  = 6  // magic (4) + version (1) + type (1)
	TokenSize   = 16 // session token carried by client packets
	BuildIDSize = 32 // build ID carried by JOIN
	HashSize    = 32 // SHA-256 of a save
	BlobSize    = 32 // size of one player's controller state for one frame
	MaxWindow   = 16 // most frame entries carried by one input packet
	InputDelay  = 3  // input sampled at local frame N applies at frame N+InputDelay
	// FirstFrame is the first frame that carries real input. Frames below it
	// have an all-zero (neutral) blob for both players and are never sent.
	FirstFrame = InputDelay
	MaxRoomLen = 32   // longest room name in bytes
	MaxChunk   = 1024 // most save bytes carried by one SAVE_CHUNK
)

// Magic is the 4-byte marker at the start of every packet.
var Magic = [4]byte{'P', 'H', 'L', 'X'}

// Packet types. Client to server types are below 0x80, server to client
// types have the high bit set.
const (
	TypeJoin      uint8 = 0x01
	TypePing      uint8 = 0x02
	TypeLeave     uint8 = 0x03
	TypeInput     uint8 = 0x04
	TypeReady     uint8 = 0x05
	TypeSaveBegin uint8 = 0x06
	TypeSaveChunk uint8 = 0x07
	TypeSaveAck   uint8 = 0x08

	TypeState         uint8 = 0x81
	TypeReject        uint8 = 0x82
	TypeInputs        uint8 = 0x83
	TypeDesync        uint8 = 0x84
	TypeClosed        uint8 = 0x85
	TypePeerWaiting   uint8 = 0x86
	TypeStart         uint8 = 0x87
	TypePeerSaveBegin uint8 = 0x88
	TypePeerSaveChunk uint8 = 0x89
	TypePeerSaveAck   uint8 = 0x8A
)

// Reject reasons.
const (
	RejectVersion    uint8 = 1 // the packet's protocol version is not the server's
	RejectFull       uint8 = 2 // the room already has two players
	RejectBadName    uint8 = 3 // the room name is empty, too long or not printable ASCII
	RejectNotInRoom  uint8 = 4 // version 1 only: the sender is not in any room
	RejectOtherRoom  uint8 = 5 // the sender's address is already in a different room
	RejectServerFull uint8 = 6 // the server has no room left for a new room
	RejectSession    uint8 = 7 // unknown session token (join first; e.g. after the room was closed)
	RejectBuild      uint8 = 8 // the JOIN's build ID differs from the room's
	RejectSaveSize   uint8 = 9 // the SAVE_BEGIN size is over the relay's limit
)

// Closed reasons.
const (
	ClosedPeerLeft    uint8 = 1 // the other player sent LEAVE
	ClosedPeerTimeout uint8 = 2 // nothing heard from the other player for the timeout plus the grace period
)

// Flags of an INPUT packet.
const (
	FlagHash uint8 = 0x01 // HashFrame and Hash are valid
)

// Flags of a STATE packet.
const (
	StateStarted  uint8 = 0x01 // the room's START was sent: frame 0 has begun
	StatePeerAway uint8 = 0x02 // the other player timed out and is in its grace period
)

// Token identifies a player's session. The relay draws it at random on JOIN.
type Token [TokenSize]byte

// BuildID identifies the client's build and game disc; opaque to the relay.
type BuildID [BuildIDSize]byte

// SaveHash is the SHA-256 of a save. All zero means "no save".
type SaveHash [HashSize]byte

// Blob is one player's opaque controller state for one frame. The server
// never interprets it.
type Blob [BlobSize]byte

// FramePair holds both players' blobs for one frame, slot 0 first.
type FramePair [2]Blob

// Errors returned by Decode.
var (
	ErrShort    = errors.New("protocol: packet too short")
	ErrMagic    = errors.New("protocol: bad magic")
	ErrVersion  = errors.New("protocol: version mismatch")
	ErrType     = errors.New("protocol: unknown packet type")
	ErrTrailing = errors.New("protocol: trailing bytes")
	ErrField    = errors.New("protocol: invalid field")
)

// Packet is any decoded packet.
type Packet interface {
	Type() uint8
	appendBody(b []byte) []byte
}

// Session is a client packet that carries a session token (all but JOIN).
type Session interface {
	Packet
	SessionToken() Token
}

// Join (client to server) asks to enter a room.
type Join struct {
	Build BuildID
	Room  string
}

// Ping (client to server) keeps the session alive while no input is sent.
type Ping struct{ Token Token }

// Leave (client to server) ends the session; the room is closed.
type Leave struct{ Token Token }

// Input (client to server) carries the sender's blobs for frames
// First .. First+len(Blobs)-1 and the acknowledgement of the INPUTS stream.
type Input struct {
	Token Token
	// Ack: the client holds both players' inputs for every frame below Ack.
	Ack uint32
	// First is the frame the first blob applies at.
	First uint32
	Blobs []Blob
	// HasHash says HashFrame/Hash are set: the client's hash of its game
	// state after simulating frame HashFrame.
	HasHash   bool
	HashFrame uint32
	Hash      uint64
}

// Ready (client to server) says the client can start frame 0 from the save
// with hash Save (zero: a new game).
type Ready struct {
	Token Token
	Save  SaveHash
}

// SaveBegin (host to server) announces a save of Size bytes with hash Hash.
type SaveBegin struct {
	Token Token
	Size  uint32
	Hash  SaveHash
}

// SaveChunk (host to server) carries save bytes Offset .. Offset+len(Data)-1.
type SaveChunk struct {
	Token  Token
	Offset uint32
	Data   []byte
}

// SaveAck (guest to server): the guest holds every save byte below Next.
type SaveAck struct {
	Token Token
	Next  uint32
}

// State (server to client) describes the sender's room.
type State struct {
	Slot       uint8 // 0 = host (player 1), 1 = player 2
	Players    uint8 // players in the room (1 or 2), counting one in its grace period
	InputDelay uint8 // frames between sampling an input and applying it
	Flags      uint8 // StateStarted, StatePeerAway
	Token      Token // the recipient's session token
}

// Reject (server to client) refuses a packet. Its layout never changes
// between versions, so a client can always read the reason.
type Reject struct{ Reason uint8 }

// Inputs (server to client) carries both players' blobs for frames
// First .. First+len(Frames)-1 and the acknowledgement of the INPUT stream.
type Inputs struct {
	// Ack: the server holds every blob of this client below frame Ack.
	Ack    uint32
	First  uint32
	Frames []FramePair
}

// Desync (server to client) reports that the two players' state hashes for
// Frame differ.
type Desync struct {
	Frame uint32
	Hash  [2]uint64 // slot 0, slot 1
}

// Closed (server to client) says the room is gone.
type Closed struct{ Reason uint8 }

// PeerWaiting (server to client) says the other player timed out; its slot is
// held for Remaining more milliseconds.
type PeerWaiting struct {
	Slot      uint8 // the absent player's slot
	Remaining uint32
}

// Start (server to client): both players are ready; frame 0 begins, from the
// save with hash Save (zero: a new game).
type Start struct{ Save SaveHash }

// PeerSaveBegin (server to guest) forwards the host's SAVE_BEGIN.
type PeerSaveBegin struct {
	Size uint32
	Hash SaveHash
}

// PeerSaveChunk (server to guest) forwards the host's SAVE_CHUNK.
type PeerSaveChunk struct {
	Offset uint32
	Data   []byte
}

// PeerSaveAck (server to host) forwards the guest's SAVE_ACK.
type PeerSaveAck struct{ Next uint32 }

func (Join) Type() uint8          { return TypeJoin }
func (Ping) Type() uint8          { return TypePing }
func (Leave) Type() uint8         { return TypeLeave }
func (Input) Type() uint8         { return TypeInput }
func (Ready) Type() uint8         { return TypeReady }
func (SaveBegin) Type() uint8     { return TypeSaveBegin }
func (SaveChunk) Type() uint8     { return TypeSaveChunk }
func (SaveAck) Type() uint8       { return TypeSaveAck }
func (State) Type() uint8         { return TypeState }
func (Reject) Type() uint8        { return TypeReject }
func (Inputs) Type() uint8        { return TypeInputs }
func (Desync) Type() uint8        { return TypeDesync }
func (Closed) Type() uint8        { return TypeClosed }
func (PeerWaiting) Type() uint8   { return TypePeerWaiting }
func (Start) Type() uint8         { return TypeStart }
func (PeerSaveBegin) Type() uint8 { return TypePeerSaveBegin }
func (PeerSaveChunk) Type() uint8 { return TypePeerSaveChunk }
func (PeerSaveAck) Type() uint8   { return TypePeerSaveAck }

func (p Ping) SessionToken() Token      { return p.Token }
func (p Leave) SessionToken() Token     { return p.Token }
func (p Input) SessionToken() Token     { return p.Token }
func (p Ready) SessionToken() Token     { return p.Token }
func (p SaveBegin) SessionToken() Token { return p.Token }
func (p SaveChunk) SessionToken() Token { return p.Token }
func (p SaveAck) SessionToken() Token   { return p.Token }

// ValidRoom reports whether name is an acceptable room name: 1..MaxRoomLen
// bytes of printable ASCII without spaces (0x21..0x7E).
func ValidRoom(name string) bool {
	if len(name) == 0 || len(name) > MaxRoomLen {
		return false
	}
	for i := 0; i < len(name); i++ {
		if name[i] < 0x21 || name[i] > 0x7E {
			return false
		}
	}
	return true
}

// Encode returns the full wire form of p.
func Encode(p Packet) []byte {
	b := make([]byte, 0, 64)
	b = append(b, Magic[:]...)
	b = append(b, Version, p.Type())
	if s, ok := p.(Session); ok {
		t := s.SessionToken()
		b = append(b, t[:]...)
	}
	return p.appendBody(b)
}

var le = binary.LittleEndian

func (p Join) appendBody(b []byte) []byte {
	b = append(b, p.Build[:]...)
	b = append(b, uint8(len(p.Room)))
	return append(b, p.Room...)
}

func (Ping) appendBody(b []byte) []byte  { return b }
func (Leave) appendBody(b []byte) []byte { return b }

func (p Input) appendBody(b []byte) []byte {
	b = le.AppendUint32(b, p.Ack)
	b = le.AppendUint32(b, p.First)
	b = append(b, uint8(len(p.Blobs)))
	var flags uint8
	if p.HasHash {
		flags |= FlagHash
	}
	b = append(b, flags)
	b = le.AppendUint32(b, p.HashFrame)
	b = le.AppendUint64(b, p.Hash)
	for i := range p.Blobs {
		b = append(b, p.Blobs[i][:]...)
	}
	return b
}

func (p Ready) appendBody(b []byte) []byte { return append(b, p.Save[:]...) }

func (p SaveBegin) appendBody(b []byte) []byte {
	b = le.AppendUint32(b, p.Size)
	return append(b, p.Hash[:]...)
}

func appendChunk(b []byte, off uint32, data []byte) []byte {
	b = le.AppendUint32(b, off)
	b = le.AppendUint16(b, uint16(len(data)))
	return append(b, data...)
}

func (p SaveChunk) appendBody(b []byte) []byte { return appendChunk(b, p.Offset, p.Data) }
func (p SaveAck) appendBody(b []byte) []byte   { return le.AppendUint32(b, p.Next) }

func (p State) appendBody(b []byte) []byte {
	b = append(b, p.Slot, p.Players, p.InputDelay, p.Flags)
	return append(b, p.Token[:]...)
}

func (p Reject) appendBody(b []byte) []byte { return append(b, p.Reason) }

func (p Inputs) appendBody(b []byte) []byte {
	b = le.AppendUint32(b, p.Ack)
	b = le.AppendUint32(b, p.First)
	b = append(b, uint8(len(p.Frames)))
	for i := range p.Frames {
		b = append(b, p.Frames[i][0][:]...)
		b = append(b, p.Frames[i][1][:]...)
	}
	return b
}

func (p Desync) appendBody(b []byte) []byte {
	b = le.AppendUint32(b, p.Frame)
	b = le.AppendUint64(b, p.Hash[0])
	return le.AppendUint64(b, p.Hash[1])
}

func (p Closed) appendBody(b []byte) []byte { return append(b, p.Reason) }

func (p PeerWaiting) appendBody(b []byte) []byte {
	b = append(b, p.Slot)
	return le.AppendUint32(b, p.Remaining)
}

func (p Start) appendBody(b []byte) []byte { return append(b, p.Save[:]...) }

func (p PeerSaveBegin) appendBody(b []byte) []byte {
	b = le.AppendUint32(b, p.Size)
	return append(b, p.Hash[:]...)
}

func (p PeerSaveChunk) appendBody(b []byte) []byte { return appendChunk(b, p.Offset, p.Data) }
func (p PeerSaveAck) appendBody(b []byte) []byte   { return le.AppendUint32(b, p.Next) }

// exact checks that body has exactly n bytes.
func exact(body []byte, n int) error {
	if len(body) != n {
		return lenErr(len(body), n)
	}
	return nil
}

// decodeChunk parses offset (4), length (2) and data.
func decodeChunk(body []byte) (uint32, []byte, error) {
	if len(body) < 6 {
		return 0, nil, ErrShort
	}
	n := int(le.Uint16(body[4:]))
	if n > MaxChunk {
		return 0, nil, fmt.Errorf("%w: chunk of %d bytes > %d", ErrField, n, MaxChunk)
	}
	if err := exact(body[6:], n); err != nil {
		return 0, nil, err
	}
	return le.Uint32(body), append([]byte(nil), body[6:]...), nil
}

// Decode parses one packet. A REJECT is decoded whatever its version byte,
// so a client of another version still learns why it was refused; every other
// type with a version other than Version returns ErrVersion.
func Decode(b []byte) (Packet, error) {
	if len(b) < HeaderSize {
		return nil, ErrShort
	}
	if [4]byte(b[:4]) != Magic {
		return nil, ErrMagic
	}
	ver, typ, body := b[4], b[5], b[HeaderSize:]
	if typ == TypeReject {
		if err := exact(body, 1); err != nil {
			return nil, err
		}
		return Reject{Reason: body[0]}, nil
	}
	if ver != Version {
		return nil, fmt.Errorf("%w: got %d, want %d", ErrVersion, ver, Version)
	}
	// Client packets other than JOIN start with the token.
	var tok Token
	if typ >= TypePing && typ <= TypeSaveAck {
		if len(body) < TokenSize {
			return nil, ErrShort
		}
		tok = Token(body[:TokenSize])
		body = body[TokenSize:]
	}
	switch typ {
	case TypeJoin:
		if len(body) < BuildIDSize+1 {
			return nil, ErrShort
		}
		n := int(body[BuildIDSize])
		if err := exact(body[BuildIDSize+1:], n); err != nil {
			return nil, err
		}
		return Join{Build: BuildID(body[:BuildIDSize]), Room: string(body[BuildIDSize+1:])}, nil
	case TypePing, TypeLeave:
		if len(body) != 0 {
			return nil, ErrTrailing
		}
		if typ == TypePing {
			return Ping{Token: tok}, nil
		}
		return Leave{Token: tok}, nil
	case TypeInput:
		const fixed = 4 + 4 + 1 + 1 + 4 + 8
		if len(body) < fixed {
			return nil, ErrShort
		}
		n := int(body[8])
		if n > MaxWindow {
			return nil, fmt.Errorf("%w: %d entries > %d", ErrField, n, MaxWindow)
		}
		if err := exact(body, fixed+n*BlobSize); err != nil {
			return nil, err
		}
		p := Input{
			Token:     tok,
			Ack:       le.Uint32(body[0:]),
			First:     le.Uint32(body[4:]),
			HasHash:   body[9]&FlagHash != 0,
			HashFrame: le.Uint32(body[10:]),
			Hash:      le.Uint64(body[14:]),
		}
		if n > 0 {
			p.Blobs = make([]Blob, n)
			for i := range p.Blobs {
				copy(p.Blobs[i][:], body[fixed+i*BlobSize:])
			}
		}
		return p, nil
	case TypeReady:
		if err := exact(body, HashSize); err != nil {
			return nil, err
		}
		return Ready{Token: tok, Save: SaveHash(body)}, nil
	case TypeSaveBegin, TypePeerSaveBegin:
		if err := exact(body, 4+HashSize); err != nil {
			return nil, err
		}
		size, h := le.Uint32(body), SaveHash(body[4:])
		if typ == TypeSaveBegin {
			return SaveBegin{Token: tok, Size: size, Hash: h}, nil
		}
		return PeerSaveBegin{Size: size, Hash: h}, nil
	case TypeSaveChunk, TypePeerSaveChunk:
		off, data, err := decodeChunk(body)
		if err != nil {
			return nil, err
		}
		if typ == TypeSaveChunk {
			return SaveChunk{Token: tok, Offset: off, Data: data}, nil
		}
		return PeerSaveChunk{Offset: off, Data: data}, nil
	case TypeSaveAck, TypePeerSaveAck:
		if err := exact(body, 4); err != nil {
			return nil, err
		}
		if typ == TypeSaveAck {
			return SaveAck{Token: tok, Next: le.Uint32(body)}, nil
		}
		return PeerSaveAck{Next: le.Uint32(body)}, nil
	case TypeState:
		if err := exact(body, 4+TokenSize); err != nil {
			return nil, err
		}
		return State{Slot: body[0], Players: body[1], InputDelay: body[2], Flags: body[3], Token: Token(body[4:])}, nil
	case TypeInputs:
		const fixed = 4 + 4 + 1
		if len(body) < fixed {
			return nil, ErrShort
		}
		n := int(body[8])
		if n > MaxWindow {
			return nil, fmt.Errorf("%w: %d entries > %d", ErrField, n, MaxWindow)
		}
		if err := exact(body, fixed+n*2*BlobSize); err != nil {
			return nil, err
		}
		p := Inputs{Ack: le.Uint32(body[0:]), First: le.Uint32(body[4:])}
		if n > 0 {
			p.Frames = make([]FramePair, n)
			for i := range p.Frames {
				o := fixed + i*2*BlobSize
				copy(p.Frames[i][0][:], body[o:])
				copy(p.Frames[i][1][:], body[o+BlobSize:])
			}
		}
		return p, nil
	case TypeDesync:
		if err := exact(body, 20); err != nil {
			return nil, err
		}
		return Desync{Frame: le.Uint32(body), Hash: [2]uint64{le.Uint64(body[4:]), le.Uint64(body[12:])}}, nil
	case TypeClosed:
		if err := exact(body, 1); err != nil {
			return nil, err
		}
		return Closed{Reason: body[0]}, nil
	case TypePeerWaiting:
		if err := exact(body, 5); err != nil {
			return nil, err
		}
		return PeerWaiting{Slot: body[0], Remaining: le.Uint32(body[1:])}, nil
	case TypeStart:
		if err := exact(body, HashSize); err != nil {
			return nil, err
		}
		return Start{Save: SaveHash(body)}, nil
	}
	return nil, fmt.Errorf("%w: 0x%02x", ErrType, typ)
}

func lenErr(got, want int) error {
	if got < want {
		return ErrShort
	}
	return ErrTrailing
}
