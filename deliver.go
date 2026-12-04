package stripstore

import (
	"encoding/json"
	"fmt"
	"path"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

func (s *Store) writeDelivery(r *row) error {
	data, err := json.Marshal(r.delivery)
	if err != nil {
		return err
	}
	_, err = s.db.Exec(`UPDATE landing SET delivery = ? WHERE key = ?`, string(data), r.Key())
	return err
}

// IsDelivering says whether a PR's delivery is still followed.
func (s *Store) IsDelivering(n records.Note) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	return r != nil && r.delivering()
}

// Usual is a repo's usual seconds for a check or stage, 0 when unknown.
func (s *Store) Usual(repo, name string) int64 {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.usual(repo, name)
}

// Delivering lists the merged PRs handed over whose delivery is still followed.
func (s *Store) Delivering() []DeliveringPR {
	s.mu.Lock()
	defer s.mu.Unlock()
	var out []DeliveringPR
	for _, r := range s.prs {
		if r.delivering() {
			out = append(out, DeliveringPR{r.Note, r.delivery})
		}
	}
	return out
}

// DeliveringPR is a merged PR and how far its delivery has come.
type DeliveringPR struct {
	records.Note
	Delivery records.Delivery
}

func (r *row) delivering() bool {
	return r.land && r.State == "merged" && r.delivery.Open()
}

// Deliver records how far a PR's delivery has come and what, if anything, its session
// has to hear about it, and says whether either is news. Once delivered, its release
// record is kept for its work package (TicketRecords), and its owner hears nothing of it
// unless it continues on the PR (AGT-83, SES-465): then it hears it with the rest it
// named once none of them is in flight.
func (s *Store) Deliver(n records.Note, d records.Delivery, problem string) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if r == nil || !r.land {
		return false, nil
	}
	before, _ := json.Marshal(r.delivery)
	after, _ := json.Marshal(d)
	news := string(before) != string(after) || r.problem != problem
	if !news {
		return false, nil
	}
	if r.problem != problem {
		r.problem, r.problemHead, r.told = problem, "", nil
	}
	landed := d.Done && !r.delivery.Done
	if d.Done && r.delivery.Done {
		d.Quiet, d.Continues = r.delivery.Quiet, r.delivery.Continues
	}
	if landed {
		r.told = nil
		continues := r.owner != "" && s.continues[r.Key()]
		// The release record says a session that chose to go on did (ATC-295).
		d.Quiet, d.Continues = !continues, continues
		if d.Quiet && r.owner != "" {
			r.hear(r.owner)
		}
	}
	r.delivery = d
	if err := s.writeLanding(r); err != nil {
		return false, err
	}
	if err := s.writeDelivery(r); err != nil {
		return false, err
	}
	if landed && r.State == "merged" && d.Ticket != "" {
		return true, s.addTicketRecord(r, !d.Quiet)
	}
	return true, nil
}

// Waiting is what session is waiting on strip-owner for, "" for nothing: a PR it owns
// that hasn't landed, or one landed and still on its way, with nothing for the
// session to fix. Of several, it names the first handed over, so the hold stays put while
// they land, and the done sound waits for the last: its window is alerted then, or the
// session woken if it continues (AGT-83). With
// none of its own, it is the first PR it waits on from outside, as a remote wait
// (wait.go), which it opted into. A grant it
// asked Nelson for comes before all of them, since the session can't go on without his
// decision (approval.go).
func (s *Store) Waiting(session string) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	if hold := s.approvalHold(session); hold != "" {
		return hold
	}
	var first, remote *row
	for _, r := range s.prs {
		if r.waits(session) && (first == nil || r.before(first)) {
			first = r
		}
		if r.remoteWaits(session) && (remote == nil || r.before(remote)) {
			remote = r
		}
	}
	switch {
	case first == nil && remote != nil:
		return remoteHold(remote)
	case first == nil:
		return ""
	case !first.Done():
		return "landing " + path.Base(first.Repo) + " #" + fmt.Sprint(first.Number)
	default:
		return first.delivery.Doing(s.usual)
	}
}

// waits says session waits on r: a PR it owns, handed over, with nothing for it to fix,
// that hasn't landed or is landed and still on its way.
func (r *row) waits(session string) bool {
	return r.owner == session && r.land && r.problem == "" && (!r.Done() || r.delivering())
}

// WaitingPhases is each PR session waits on strip-owner for, the PRs Waiting picks from,
// by key with its phase: those it owns and those it waits on from outside (wait.go).
func (s *Store) WaitingPhases(session string) map[string]string {
	s.mu.Lock()
	defer s.mu.Unlock()
	phases := map[string]string{}
	for key, r := range s.prs {
		if r.waits(session) || r.remoteWaits(session) {
			phases[key] = r.Phase()
		}
	}
	return phases
}

// RemoteWaits is each PR session waits on from outside, by key (wait.go).
func (s *Store) RemoteWaits(session string) map[string]bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	keys := map[string]bool{}
	for key, r := range s.prs {
		if r.remoteWaits(session) {
			keys[key] = true
		}
	}
	return keys
}

// PhaseOf finds the PR a hold names by its repo's last part and number, as pr land's
// "landing r #1" does, preferring one session owns, then one it holds: its key and phase.
func (s *Store) PhaseOf(session, repo string, number int) (key, phase string, ok bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	best := -1
	for k, r := range s.prs {
		if r.Number != number || path.Base(r.Repo) != repo {
			continue
		}
		_, linked := r.links[session]
		rank := 0
		if r.owner == session {
			rank = 2
		} else if linked {
			rank = 1
		}
		if rank > best || rank == best && k < key {
			best, key, phase = rank, k, r.Phase()
		}
	}
	return key, phase, best >= 0
}
