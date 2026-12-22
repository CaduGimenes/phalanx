package fakeclient

import (
	"bytes"
	"context"
	"crypto/sha256"
	"fmt"
	"math/rand"
	"time"

	"phalanx/server/protocol"
)

// Save transfer tuning of the fake host.
const (
	saveWindow    = 64 // chunks in flight beyond the guest's acknowledgement
	chunksPerTick = 16 // chunks sent per tick
	beginEvery    = 20 * time.Millisecond
	readyEvery    = 10 * time.Millisecond
)

// SaveData is the synthetic save of n bytes the fake host sends; the guest
// computes it too, to check what arrived.
func SaveData(n int) []byte {
	b := make([]byte, n)
	rand.New(rand.NewSource(int64(n))).Read(b)
	return b
}

// prestart runs from the full room to START: the host sends its save (if
// opts.SaveSize > 0), the guest receives and verifies it, and both repeat
// READY until START arrives.
func prestart(ctx context.Context, opts Options, slot int, tok protocol.Token,
	pkts <-chan protocol.Packet, tick <-chan time.Time,
	send func(protocol.Packet), drop func() bool, res *Result) error {
	var (
		// Host.
		save    []byte
		hash    protocol.SaveHash
		begun   bool   // the guest acknowledged SAVE_BEGIN
		acked   uint32 // the guest holds every byte below this
		cursor  uint32 // next chunk to send, in [acked, acked+window)
		nextBeg time.Time
		// Guest.
		haveBegin bool
		size      uint32
		want      protocol.SaveHash
		buf       []byte
		got       = map[uint32]bool{} // chunk offsets held at or past next
		next      uint32              // every byte below this is held
		verified  protocol.SaveHash   // hash of the verified save, zero until then
		// Both.
		nextReady time.Time
	)
	if slot == 0 && opts.SaveSize > 0 {
		save = SaveData(opts.SaveSize)
		hash = sha256.Sum256(save)
	}
	for {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case p, ok := <-pkts:
			if !ok {
				return ctx.Err()
			}
			if drop() {
				res.Dropped++
				continue
			}
			switch m := p.(type) {
			case protocol.Start:
				res.Save = m.Save
				return checkStart(opts, slot, m.Save, hash, buf, verified, res)
			case protocol.PeerSaveAck: // host
				begun = true
				if m.Next > acked {
					acked = m.Next
				}
				cursor = max(cursor, acked)
			case protocol.PeerSaveBegin: // guest
				if !haveBegin {
					if m.Size > 64<<20 {
						return fmt.Errorf("save of %d bytes announced", m.Size)
					}
					haveBegin, size, want, buf = true, m.Size, m.Hash, make([]byte, m.Size)
				}
				send(protocol.SaveAck{Token: tok, Next: next})
			case protocol.PeerSaveChunk: // guest
				if !haveBegin {
					continue // SAVE_BEGIN lost: the host repeats it until acknowledged
				}
				end := uint64(m.Offset) + uint64(len(m.Data))
				if m.Offset >= next && end <= uint64(size) && !got[m.Offset] {
					copy(buf[m.Offset:], m.Data)
					got[m.Offset] = true
					for got[next] {
						delete(got, next)
						next = min(next+protocol.MaxChunk, size)
					}
					if next == size && verified == (protocol.SaveHash{}) {
						if sha256.Sum256(buf) != want {
							return fmt.Errorf("slot %d: received save does not match its hash", slot)
						}
						verified = want
					}
				}
				send(protocol.SaveAck{Token: tok, Next: next})
			case protocol.Closed:
				return fmt.Errorf("room closed: reason %d", m.Reason)
			case protocol.Reject:
				return fmt.Errorf("rejected: reason %d", m.Reason)
			}
			continue
		case <-tick:
		}

		now := time.Now()
		switch {
		case save != nil && !begun:
			if now.After(nextBeg) {
				send(protocol.SaveBegin{Token: tok, Size: uint32(len(save)), Hash: hash})
				nextBeg = now.Add(beginEvery)
			}
		case save != nil && acked < uint32(len(save)):
			// Cycle over the window of unacknowledged chunks.
			end := min(uint64(acked)+saveWindow*protocol.MaxChunk, uint64(len(save)))
			for i := 0; i < chunksPerTick; i++ {
				if uint64(cursor) >= end {
					cursor = acked
				}
				n := min(uint64(cursor)+protocol.MaxChunk, end) - uint64(cursor)
				send(protocol.SaveChunk{Token: tok, Offset: cursor, Data: save[cursor : uint64(cursor)+n]})
				cursor += uint32(n)
			}
		default:
			if now.After(nextReady) {
				h := hash // host: its save, or zero
				if slot == 1 {
					h = verified
				}
				send(protocol.Ready{Token: tok, Save: h})
				nextReady = now.Add(readyEvery)
			}
		}
	}
}

// checkStart checks that START carries the save this client expects.
func checkStart(opts Options, slot int, got, hash protocol.SaveHash, buf []byte, verified protocol.SaveHash, res *Result) error {
	if opts.SaveSize == 0 {
		if got != (protocol.SaveHash{}) {
			return fmt.Errorf("slot %d: START with a save, none sent", slot)
		}
		return nil
	}
	if slot == 0 {
		if got != hash {
			return fmt.Errorf("host: START save hash differs from the save sent")
		}
		res.SaveBytes = opts.SaveSize
		return nil
	}
	if got != verified || verified == (protocol.SaveHash{}) {
		return fmt.Errorf("guest: START save hash is not the save received")
	}
	if !bytes.Equal(buf, SaveData(opts.SaveSize)) {
		return fmt.Errorf("guest: received save differs from the host's")
	}
	res.SaveBytes = len(buf)
	return nil
}
