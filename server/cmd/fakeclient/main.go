// Command fakeclient plays one or two fake lockstep clients against a running
// relay, with optional packet loss, and checks that every frame's inputs
// arrive complete and in order. Before frame 0 the host sends a synthetic save
// that the guest checks byte for byte.
//
//	go run ./cmd/fakeclient -server 127.0.0.1:27015 -loss 0.2
package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"sync"
	"time"

	"phalanx/server/fakeclient"
)

func main() {
	server := flag.String("server", "127.0.0.1:27015", "relay address")
	room := flag.String("room", "fake", "room name")
	frames := flag.Uint("frames", 600, "frames to simulate")
	loss := flag.Float64("loss", 0.2, "probability of dropping each packet, both directions")
	step := flag.Duration("step", time.Second/60, "time per frame")
	pair := flag.Bool("pair", true, "run both players in this process (false: one player; run a second fakeclient)")
	save := flag.Int("save", 300_000, "bytes of synthetic save the host sends before frame 0 (0: new game)")
	seed := flag.Int64("seed", time.Now().UnixNano(), "loss pattern seed")
	flag.Parse()

	n := 1
	if *pair {
		n = 2
	}
	ctx, cancel := context.WithTimeout(context.Background(), time.Duration(*frames)**step*20+30*time.Second)
	defer cancel()
	var wg sync.WaitGroup
	failed := false
	var mu sync.Mutex
	for i := 0; i < n; i++ {
		wg.Add(1)
		go func(i int) {
			defer wg.Done()
			r, err := fakeclient.Run(ctx, fakeclient.Options{
				Server: *server, Room: *room, Frames: uint32(*frames), Loss: *loss,
				Seed: *seed + int64(i), Step: *step, SaveSize: *save,
			})
			mu.Lock()
			defer mu.Unlock()
			if err != nil {
				fmt.Fprintf(os.Stderr, "client %d: %v\n", i, err)
				failed = true
				return
			}
			fmt.Printf("client %d: slot %d, %d frames ok, %d packets sent, %d dropped on purpose", i, r.Slot, r.Simulated, r.Sent, r.Dropped)
			if r.SaveBytes > 0 {
				fmt.Printf(", save of %d bytes verified", r.SaveBytes)
			}
			if r.Desync != nil {
				fmt.Printf(", DESYNC at frame %d", r.Desync.Frame)
			}
			fmt.Println()
		}(i)
	}
	wg.Wait()
	if failed {
		os.Exit(1)
	}
}
