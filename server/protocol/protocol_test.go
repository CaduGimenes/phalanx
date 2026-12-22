package protocol

import (
	"errors"
	"reflect"
	"testing"
)

func blob(seed byte) Blob {
	var b Blob
	for i := range b {
		b[i] = seed + byte(i)
	}
	return b
}

func TestRoundTrip(t *testing.T) {
	window := make([]Blob, MaxWindow)
	pairs := make([]FramePair, MaxWindow)
	for i := range window {
		window[i] = blob(byte(i))
		pairs[i] = FramePair{blob(byte(i)), blob(byte(100 + i))}
	}
	tok := Token{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16}
	h := SaveHash{0xaa, 31: 0x55}
	full := make([]byte, MaxChunk)
	for i := range full {
		full[i] = byte(i * 7)
	}
	cases := []Packet{
		Join{Build: BuildID{9, 31: 8}, Room: "spartans"},
		Join{Room: "x"},
		Ping{Token: tok},
		Leave{Token: tok},
		Input{Token: tok, Ack: 3, First: 3},
		Input{Token: tok, Ack: 7, First: 5, Blobs: []Blob{blob(1)}},
		Input{Token: tok, Ack: 1 << 30, First: 1<<30 + 1, Blobs: window, HasHash: true, HashFrame: 1<<30 - 4, Hash: 0xdeadbeefcafef00d},
		Ready{Token: tok},
		Ready{Token: tok, Save: h},
		SaveBegin{Token: tok, Size: 300000, Hash: h},
		SaveChunk{Token: tok, Offset: 1024, Data: []byte{1, 2, 3}},
		SaveChunk{Token: tok, Offset: 0, Data: full},
		SaveAck{Token: tok, Next: 2048},
		State{Slot: 1, Players: 2, InputDelay: InputDelay, Flags: StateStarted | StatePeerAway, Token: tok},
		PeerWaiting{Slot: 1, Remaining: 9500},
		Start{},
		Start{Save: h},
		PeerSaveBegin{Size: 7, Hash: h},
		PeerSaveChunk{Offset: 5, Data: []byte{9, 9}},
		PeerSaveAck{Next: 77},
		Reject{Reason: RejectFull},
		Inputs{Ack: 9, First: 3},
		Inputs{Ack: 9, First: 3, Frames: pairs},
		Desync{Frame: 1234, Hash: [2]uint64{1, 0xffffffffffffffff}},
		Closed{Reason: ClosedPeerTimeout},
	}
	for _, p := range cases {
		b := Encode(p)
		if string(b[:4]) != "PHLX" || b[4] != Version || b[5] != p.Type() {
			t.Fatalf("%T: bad header % x", p, b[:6])
		}
		if _, ok := p.(Session); ok && Token(b[HeaderSize:]) != tok {
			t.Fatalf("%T: token not right after the header", p)
		}
		got, err := Decode(b)
		if err != nil {
			t.Fatalf("%T: decode: %v", p, err)
		}
		if !reflect.DeepEqual(got, p) {
			t.Fatalf("round trip:\n got %#v\nwant %#v", got, p)
		}
	}
}

func TestSizes(t *testing.T) {
	window := make([]Blob, MaxWindow)
	pairs := make([]FramePair, MaxWindow)
	if n := len(Encode(Input{Blobs: window})); n != HeaderSize+TokenSize+22+MaxWindow*BlobSize {
		t.Fatalf("full INPUT is %d bytes", n)
	}
	sizes := []struct {
		p    Packet
		want int
	}{
		{Join{Room: "ab"}, 6 + 32 + 1 + 2},
		{Ping{}, 22},
		{Leave{}, 22},
		{Ready{}, 54},
		{SaveBegin{}, 58},
		{SaveAck{}, 26},
		{State{}, 26},
		{PeerWaiting{}, 11},
		{Start{}, 38},
		{PeerSaveBegin{}, 42},
		{PeerSaveAck{}, 10},
		{SaveChunk{}, 28},
		{PeerSaveChunk{}, 12},
		{Reject{Reason: 1}, 7},
		{Closed{Reason: 1}, 7},
		{Desync{}, 26},
		{Inputs{}, 15},
		{Input{}, 44},
	}
	for _, c := range sizes {
		if n := len(Encode(c.p)); n != c.want {
			t.Errorf("%T is %d bytes, want %d", c.p, n, c.want)
		}
	}
	if n := len(Encode(SaveChunk{Data: make([]byte, MaxChunk)})); n > 1200 {
		t.Fatalf("full SAVE_CHUNK is %d bytes, over a safe UDP payload", n)
	}
	n := len(Encode(Inputs{Frames: pairs}))
	if n != HeaderSize+9+MaxWindow*2*BlobSize {
		t.Fatalf("full INPUTS is %d bytes", n)
	}
	if n > 1200 {
		t.Fatalf("full INPUTS is %d bytes, over a safe UDP payload", n)
	}
}

func TestDecodeErrors(t *testing.T) {
	good := Encode(Input{Ack: 3, First: 3, Blobs: []Blob{blob(0)}})
	chunk := Encode(SaveChunk{Offset: 0, Data: []byte{1, 2}})
	mod := func(f func(b []byte) []byte) []byte {
		b := append([]byte(nil), good...)
		return f(b)
	}
	cases := []struct {
		name string
		data []byte
		want error
	}{
		{"empty", nil, ErrShort},
		{"header only", good[:5], ErrShort},
		{"magic", mod(func(b []byte) []byte { b[0] = 'X'; return b }), ErrMagic},
		{"version", mod(func(b []byte) []byte { b[4] = Version + 1; return b }), ErrVersion},
		{"type", mod(func(b []byte) []byte { b[5] = 0x7f; return b }), ErrType},
		{"truncated", good[:len(good)-1], ErrShort},
		{"trailing", append(append([]byte(nil), good...), 0), ErrTrailing},
		{"count", mod(func(b []byte) []byte { b[HeaderSize+TokenSize+8] = MaxWindow + 1; return b }), ErrField},
		{"ping body", append(Encode(Ping{}), 0), ErrTrailing},
		{"ping no token", Encode(Ping{})[:HeaderSize+TokenSize-1], ErrShort},
		{"join length", append(Encode(Join{Room: "ab"}), 'c'), ErrTrailing},
		{"join no build", Encode(Join{Room: "ab"})[:HeaderSize+BuildIDSize], ErrShort},
		{"state short", Encode(State{})[:HeaderSize+2], ErrShort},
		{"ready short", Encode(Ready{})[:HeaderSize+TokenSize+31], ErrShort},
		{"chunk length", append(append([]byte(nil), chunk...), 0), ErrTrailing},
		{"chunk too big", Encode(SaveChunk{Data: make([]byte, MaxChunk+1)}), ErrField},
	}
	for _, c := range cases {
		if _, err := Decode(c.data); !errors.Is(err, c.want) {
			t.Errorf("%s: got %v, want %v", c.name, err, c.want)
		}
	}
}

// A REJECT stays readable whatever the version, so a client learns why it was
// refused.
func TestRejectAnyVersion(t *testing.T) {
	b := Encode(Reject{Reason: RejectVersion})
	b[4] = 200
	p, err := Decode(b)
	if err != nil || p != (Reject{Reason: RejectVersion}) {
		t.Fatalf("got %v, %v", p, err)
	}
}

func TestValidRoom(t *testing.T) {
	for name, want := range map[string]bool{
		"":                                  false,
		"a":                                 true,
		"Room-42_x":                         true,
		"has space":                         false,
		"tab\t":                             false,
		"é":                                 false,
		"12345678901234567890123456789012":  true,
		"123456789012345678901234567890123": false,
	} {
		if ValidRoom(name) != want {
			t.Errorf("ValidRoom(%q) != %v", name, want)
		}
	}
}
