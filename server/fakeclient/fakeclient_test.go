package fakeclient

import (
	"context"
	"crypto/sha256"
	"fmt"
	"io"
	"log/slog"
	"net"
	"sync"
	"testing"
	"time"

	"phalanx/server/protocol"
	"phalanx/server/relay"
)

// startRelay runs a relay on a free localhost port.
func startRelay(t *testing.T) string {
	t.Helper()
	conn, err := net.ListenUDP("udp", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	s := relay.New(relay.Config{Logger: slog.New(slog.NewTextHandler(io.Discard, nil))})
	go func() { done <- relay.Serve(ctx, conn, s) }()
	t.Cleanup(func() {
		cancel()
		if err := <-done; err != nil {
			t.Errorf("relay: %v", err)
		}
		conn.Close()
	})
	return conn.LocalAddr().String()
}

func runPair(t *testing.T, a, b Options) [2]Result {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	var res [2]Result
	var errs [2]error
	var wg sync.WaitGroup
	for i, o := range []Options{a, b} {
		wg.Add(1)
		go func() {
			defer wg.Done()
			res[i], errs[i] = Run(ctx, o)
		}()
	}
	wg.Wait()
	for i, err := range errs {
		if err != nil {
			t.Fatalf("client %d: %v", i, err)
		}
	}
	if res[0].Slot == res[1].Slot {
		t.Fatalf("both clients got slot %d", res[0].Slot)
	}
	return res
}

// Two clients lose a quarter of their packets each way. The host first sends
// a 300 KB save, which must reach the guest byte for byte (Run checks it and
// its hash); then every frame's inputs must reach both, in order (Run fails
// on any wrong or missing frame).
func TestLossyLockstep(t *testing.T) {
	addr := startRelay(t)
	const frames = 1200
	const save = 300_000
	o := Options{Server: addr, Room: "lossy", Frames: frames, Loss: 0.25, SaveSize: save}
	a, b := o, o
	a.Seed, b.Seed = 1, 2
	res := runPair(t, a, b)
	for i, r := range res {
		if r.SaveBytes != save || r.Save != sha256.Sum256(SaveData(save)) {
			t.Fatalf("client %d: save %d bytes, hash %x", i, r.SaveBytes, r.Save)
		}
		if r.Simulated != frames {
			t.Fatalf("client %d simulated %d frames", i, r.Simulated)
		}
		if r.Desync != nil {
			t.Fatalf("client %d: unexpected desync %+v", i, *r.Desync)
		}
		if r.Dropped == 0 {
			t.Fatalf("client %d dropped nothing: loss not exercised", i)
		}
		t.Logf("client %d (slot %d): %d sent, %d dropped", i, r.Slot, r.Sent, r.Dropped)
	}
}

// No save: both start a new game.
func TestLosslessLockstep(t *testing.T) {
	addr := startRelay(t)
	o := Options{Server: addr, Room: "clean", Frames: 300}
	for i, r := range runPair(t, o, o) {
		if r.Save != (protocol.SaveHash{}) || r.SaveBytes != 0 {
			t.Fatalf("client %d started from a save", i)
		}
	}
}

// A save that is not a whole number of chunks, with heavy loss.
func TestLossySaveTransfer(t *testing.T) {
	addr := startRelay(t)
	const save = 4*protocol.MaxChunk + 17
	o := Options{Server: addr, Room: "save", Frames: 10, Loss: 0.4, SaveSize: save}
	a, b := o, o
	a.Seed, b.Seed = 5, 6
	for i, r := range runPair(t, a, b) {
		if r.SaveBytes != save {
			t.Fatalf("client %d: save %d bytes", i, r.SaveBytes)
		}
	}
}

// A client of another build is refused.
func TestBuildMismatch(t *testing.T) {
	addr := startRelay(t)
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	host := make(chan error, 1)
	go func() {
		_, err := Run(ctx, Options{Server: addr, Room: "b", Frames: 10, Build: protocol.BuildID{1}})
		host <- err
	}()
	time.Sleep(200 * time.Millisecond) // let the host open the room
	_, err := Run(ctx, Options{Server: addr, Room: "b", Frames: 10, Build: protocol.BuildID{2}})
	if want := fmt.Sprintf("rejected: reason %d", protocol.RejectBuild); err == nil || err.Error() != want {
		t.Fatalf("got %v, want %q", err, want)
	}
	cancel()
	<-host
}

// One client's state hash goes wrong at frame 100: both must hear of it. No
// simulated loss here: the relay repeats a DESYNC only once a second, and the
// clients finish sooner than that.
func TestDesyncReported(t *testing.T) {
	addr := startRelay(t)
	o := Options{Server: addr, Room: "desync", Frames: 300}
	a, b := o, o
	b.CorruptHashAt = 100
	res := runPair(t, a, b)
	for i, r := range res {
		if r.Desync == nil {
			t.Fatalf("client %d got no desync report", i)
		}
		if r.Desync.Frame < 100 {
			t.Fatalf("client %d: desync at frame %d, before the corruption", i, r.Desync.Frame)
		}
		if r.Desync.Hash[0]^r.Desync.Hash[1] != 1 {
			t.Fatalf("client %d: hashes %x %x", i, r.Desync.Hash[0], r.Desync.Hash[1])
		}
	}
}

func TestExpectedBlobNeutralBeforeFirstFrame(t *testing.T) {
	for f := uint32(0); f < protocol.FirstFrame; f++ {
		if ExpectedBlob(0, f) != (protocol.Blob{}) {
			t.Fatalf("frame %d not neutral", f)
		}
	}
}
