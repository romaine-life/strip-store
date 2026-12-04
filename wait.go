package stripstore

import (
	"errors"
	"fmt"
	"path"
	"strings"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// A remote wait is a session waiting on a PR another session owns (AGT-59): one handed
// over by pull-request create, which the session needs delivered before it can go on. The session
// opts in with `strip-owner wait <PR URL>` and becomes one of the PR's waiters, beside its
// one owner (own.go), which keeps hearing everything it heard before (AGT-37). A waiter is
// held while the PR lands and is delivered, as the owner is, and hears once, when it is
// delivered or closed, a notice of its own saying it was a remote wait; a problem the
// owner hears is a stall, which the waiter hears once as such, and it waits on through
// the owner's fix. A PR the owner isn't following is followed once it is merged.

const waitSchema = `CREATE TABLE IF NOT EXISTS land_waiters (
	key TEXT NOT NULL, session TEXT NOT NULL, heard TEXT NOT NULL DEFAULT '', PRIMARY KEY (key, session));`

// loadWaiters reads each PR's waiters, with the problem each last heard.
func (s *Store) loadWaiters() error {
	rows, err := s.db.Query(`SELECT key, session, heard FROM land_waiters`)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var key, session, heard string
		if err := rows.Scan(&key, &session, &heard); err != nil {
			return err
		}
		if r := s.prs[key]; r != nil {
			if r.waiters == nil {
				r.waiters = map[string]string{}
			}
			r.waiters[session] = heard
		}
	}
	return rows.Err()
}

// Wait makes session a waiter on a recorded PR, linking it to the session's strip. The
// PR's owner hears its landing already, so it can't wait on it as well. A session already
// waiting keeps the problem it heard.
func (s *Store) Wait(n records.Note, session string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	switch {
	case session == "":
		return errors.New("a remote wait is a session's: run it in a Claude or Codex conversation")
	case r == nil:
		return fmt.Errorf("%s isn't recorded here", n.Key())
	case r.owner == session:
		return fmt.Errorf("this session owns %s, so it hears its landing already", n.Key())
	}
	_, waiting := r.waiters[session]
	_, linked := r.links[session]
	if waiting && linked {
		return nil
	}
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if !waiting {
		if _, err := tx.Exec(`INSERT INTO land_waiters (key, session, heard) VALUES (?, ?, '')`, r.Key(), session); err != nil {
			return err
		}
	}
	if !linked {
		if err := writeLink(tx, r.Key(), session, ""); err != nil {
			return err
		}
	}
	if err := tx.Commit(); err != nil {
		return err
	}
	if r.waiters == nil {
		r.waiters = map[string]string{}
	}
	if !waiting {
		r.waiters[session] = ""
	}
	if !linked {
		r.links[session] = ""
	}
	return nil
}

// FollowWaited marks a merged PR someone waits on for landing, so strip-owner follows it
// to delivered, as AGT-23 does a rerun one, and gives it to no owner. It says whether the
// PR's delivery is followed now. An open PR is left as it is: handing one over would
// queue it, or on GitHub land it, which is its owner's call, so it is followed once merged.
func (s *Store) FollowWaited(n records.Note) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if r == nil || len(r.waiters) == 0 {
		return false, nil
	}
	if !r.land && r.State == "merged" {
		if err := s.mark(r); err != nil {
			return false, err
		}
	}
	return r.delivering(), nil
}

// RemoteOver says whether session's remote wait on the PR is over, with what it hears
// waiting to be told: delivered, or closed without landing.
func (s *Store) RemoteOver(n records.Note, session string) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if r == nil {
		return false
	}
	_, ok := r.waiters[session]
	return ok && r.remoteOver()
}

// remoteOver says a waiter has no more to wait for: the PR closed, or was delivered.
func (r *row) remoteOver() bool {
	return r.State == "closed" || r.State == "merged" && r.land && r.delivery.Done
}

// remoteWaits says session waits on r from outside: a waiter, with no problem standing,
// on a PR not yet delivered or closed.
func (r *row) remoteWaits(session string) bool {
	_, ok := r.waiters[session]
	return ok && r.owner != session && r.problem == "" && !r.remoteOver()
}

// remoteNext is what session hasn't heard of the PRs it waits on, if anything: one over,
// or one stalled on a problem it hasn't heard.
func (s *Store) remoteNext(session string) (Tell, bool) {
	for _, r := range s.prs {
		heard, ok := r.waiters[session]
		if !ok || r.owner == session {
			// A waiter given the PR, or that handed it over first, hears it as its owner.
			continue
		}
		t := Tell{Session: session, key: r.Key(), problem: r.problem, done: r.remoteOver(), remote: true}
		switch {
		case t.done:
			t.Text = s.remoteFinished(r)
			return t, true
		case r.land && r.problem != "" && heard != r.problem:
			t.Text = s.remoteStalled(r)
			return t, true
		}
	}
	return Tell{}, false
}

// remoteTold marks t heard by its waiter: one over ends the wait, a stall is kept as
// heard. A PR that moved on since stays unheard, as Told says.
func (s *Store) remoteTold(t Tell) (bool, error) {
	r := s.prs[t.key]
	if r == nil {
		return false, nil
	}
	heard, ok := r.waiters[t.Session]
	if !ok || r.problem != t.problem || r.remoteOver() != t.done || !t.done && heard == t.problem {
		return false, nil
	}
	if t.done {
		if _, err := s.db.Exec(`DELETE FROM land_waiters WHERE key = ? AND session = ?`, r.Key(), t.Session); err != nil {
			return false, err
		}
		delete(r.waiters, t.Session)
		return true, nil
	}
	if _, err := s.db.Exec(`UPDATE land_waiters SET heard = ? WHERE key = ? AND session = ?`, t.problem, r.Key(), t.Session); err != nil {
		return false, err
	}
	r.waiters[t.Session] = t.problem
	return true, nil
}

// remoteFinished is a waiter's notice that its wait is over: the PR live, with the
// releases carrying it, or closed without landing. It is the waiter's, not the owner's
// delivered post: a heading saying it was a remote wait, and the facts.
func (s *Store) remoteFinished(r *row) string {
	if r.State != "merged" {
		return s.remoteNotice(r, "Remote wait over: "+records.HeadTitle(r.Note)+" closed without landing").Text("state", r.State).String()
	}
	x := s.remoteNotice(r, "Remote wait over: "+records.HeadTitle(r.Note)+" is live")
	for _, a := range r.delivery.Carried(r.Note) {
		x.Row(a[0], a[1])
	}
	return x.String()
}

// remoteStalled is a waiter's notice that the PR it waits on stopped where its owner has
// something to fix: the problem by its heading. The owner hears the problem whole.
func (s *Store) remoteStalled(r *row) string {
	waiting := "its owner's fix"
	if r.owner == "" {
		waiting = "a session to hand it over and fix it"
	}
	return s.remoteNotice(r, "Remote wait stalled: "+records.HeadTitle(r.Note)).
		Text("stalled on", problemHeading(r.problem)).
		Row("waiting for", waiting).
		String()
}

// remoteNotice starts a waiter's notice: the PR, and for the session, the one that owns
// it, whose id means nothing to Nelson (SO-12).
func (s *Store) remoteNotice(r *row, head string) *records.Notice {
	x := records.NewNotice(head, r.Title, r.URL)
	if r.owner != "" {
		x.Claude("owner", "session "+records.Code(r.owner))
	}
	return x
}

// problemHeading is what a problem says happened: a notice's bold heading, or a plain
// problem's first line.
func problemHeading(problem string) string {
	line, _, _ := strings.Cut(strings.TrimSpace(problem), "\n")
	if h, ok := strings.CutPrefix(line, "**"); ok {
		if h, ok = strings.CutSuffix(h, "**"); ok {
			return h
		}
	}
	return line
}

// remoteHold is what @claude-hold says of a remote wait.
func remoteHold(r *row) string {
	return "remote wait on " + path.Base(r.Repo) + " #" + fmt.Sprint(r.Number)
}
