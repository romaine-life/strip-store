package stripstore

import (
	"database/sql"
	"encoding/json"
	"errors"
	"slices"
	"strings"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// A PR handed over for landing is followed by strip-owner to delivered (deliver.go):
// merge-queue lands a Forgejo PR (RLMQ-1) and strip-owner a GitHub one. The session that
// owns it (own.go) stops, with its notes already on the PR's work package, and hears back
// through Wake only with what it has to fix, or that the PR closed without landing. A clean
// landing wakes nobody (AGT-83): strip-owner comments the release record on the work
// package and closes it once none of its PRs is still in flight (ticketrecord.go), and the
// session's window is alerted once its last PR in flight lands. A session with more to do
// after a PR lands chooses to continue on it, naming it (Continue, ATC-295, SES-465): it is
// woken once the PRs it named have all landed, with their release records together, and
// their work package is left open.

const landSchema = `
CREATE TABLE IF NOT EXISTS landing (
	key TEXT PRIMARY KEY, problem TEXT NOT NULL, delivery TEXT NOT NULL DEFAULT '',
	problem_head TEXT NOT NULL DEFAULT '');
CREATE TABLE IF NOT EXISTS land_told (key TEXT NOT NULL, session TEXT NOT NULL, PRIMARY KEY (key, session));
CREATE TABLE IF NOT EXISTS land_continue_pr (key TEXT PRIMARY KEY);
CREATE TABLE IF NOT EXISTS land_order (key TEXT PRIMARY KEY, handed INTEGER NOT NULL);
DROP TABLE IF EXISTS land_alerts;`

// landingColumns adds the columns an older database doesn't have: the delivery (AHT-69),
// whose PRs' sessions already heard they landed, so an empty one reads as delivered; and
// the head a problem was found on (AHT-85), which an older problem has none of, so it
// stands until a look at the PR replaces it.
func landingColumns(db *sql.DB) error {
	for _, column := range []string{"delivery", "problem_head"} {
		var have int
		if err := db.QueryRow(`SELECT COUNT(*) FROM pragma_table_info('landing') WHERE name = ?`, column).Scan(&have); err != nil {
			return err
		}
		if have > 0 {
			continue
		}
		if _, err := db.Exec(`ALTER TABLE landing ADD COLUMN ` + column + ` TEXT NOT NULL DEFAULT ''`); err != nil {
			return err
		}
	}
	return nil
}

// landingTold moves an older database's one told flag per PR to land_told (AGENT-241): a
// PR its sessions had heard of is marked heard by each session linked to it then.
func landingTold(db *sql.DB) error {
	var have int
	if err := db.QueryRow(`SELECT COUNT(*) FROM pragma_table_info('landing') WHERE name = 'told'`).Scan(&have); err != nil || have == 0 {
		return err
	}
	tx, err := db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if _, err := tx.Exec(`INSERT OR IGNORE INTO land_told (key, session)
		SELECT landing.key, links.session FROM landing JOIN links ON links.key = landing.key WHERE landing.told != 0`); err != nil {
		return err
	}
	if _, err := tx.Exec(`ALTER TABLE landing DROP COLUMN told`); err != nil {
		return err
	}
	return tx.Commit()
}

func (s *Store) loadLanding() error {
	if err := landingColumns(s.db); err != nil {
		return err
	}
	if err := landingTold(s.db); err != nil {
		return err
	}
	rows, err := s.db.Query(`SELECT key, problem, delivery, problem_head FROM landing`)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var key, problem, delivery, head string
		if err := rows.Scan(&key, &problem, &delivery, &head); err != nil {
			return err
		}
		if r := s.prs[key]; r != nil {
			r.land, r.problem, r.problemHead = true, problem, head
			if delivery != "" {
				if err := json.Unmarshal([]byte(delivery), &r.delivery); err != nil {
					return err
				}
			} else if r.Done() {
				r.problem, r.problemHead, r.delivery.Done = "", "", true
				for session := range r.links {
					r.hear(session)
				}
			}
		}
	}
	if err := rows.Err(); err != nil {
		return err
	}
	told, err := s.db.Query(`SELECT key, session FROM land_told`)
	if err != nil {
		return err
	}
	defer told.Close()
	for told.Next() {
		var key, session string
		if err := told.Scan(&key, &session); err != nil {
			return err
		}
		if r := s.prs[key]; r != nil && r.land {
			r.hear(session)
		}
	}
	if err := told.Err(); err != nil {
		return err
	}
	order, err := s.db.Query(`SELECT key, handed FROM land_order`)
	if err != nil {
		return err
	}
	defer order.Close()
	for order.Next() {
		var key string
		var handed int64
		if err := order.Scan(&key, &handed); err != nil {
			return err
		}
		if r := s.prs[key]; r != nil {
			r.handed = handed
		}
	}
	if err := order.Err(); err != nil {
		return err
	}
	continuing, err := s.db.Query(`SELECT key FROM land_continue_pr`)
	if err != nil {
		return err
	}
	defer continuing.Close()
	for continuing.Next() {
		var key string
		if err := continuing.Scan(&key); err != nil {
			return err
		}
		s.continues[key] = true
	}
	return continuing.Err()
}

// takeSessionContinues turns each continue kept from when a session chose it for all its
// PRs (ATC-295) into one on each PR that session still has in flight (SES-465), and drops
// the table that kept them. It runs once the PRs' owners are read.
func (s *Store) takeSessionContinues() error {
	var n int
	if err := s.db.QueryRow(`SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'land_continue'`).Scan(&n); err != nil || n == 0 {
		return err
	}
	rows, err := s.db.Query(`SELECT session FROM land_continue`)
	if err != nil {
		return err
	}
	var sessions []string
	for rows.Next() {
		var session string
		if err := rows.Scan(&session); err != nil {
			rows.Close()
			return err
		}
		sessions = append(sessions, session)
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		return err
	}
	for _, session := range sessions {
		if err := s.continueInFlight(session); err != nil {
			return err
		}
	}
	_, err = s.db.Exec(`DROP TABLE land_continue`)
	return err
}

// continueInFlight has session continue on each PR it owns still in flight. Callers hold
// mu, or are opening the store.
func (s *Store) continueInFlight(session string) error {
	for _, r := range s.prs {
		if r.owner == session && r.inFlight() {
			if err := s.setContinue(r.Key(), true); err != nil {
				return err
			}
		}
	}
	return nil
}

// setContinue records whether the session that owns the PR key names goes on once that PR
// lands: from its choosing to continue on it until the wake that tells it the PR landed.
// Callers hold mu.
func (s *Store) setContinue(key string, on bool) error {
	var err error
	if on {
		_, err = s.db.Exec(`INSERT OR IGNORE INTO land_continue_pr (key) VALUES (?)`, key)
	} else {
		_, err = s.db.Exec(`DELETE FROM land_continue_pr WHERE key = ?`, key)
	}
	if err != nil {
		return err
	}
	if on {
		s.continues[key] = true
	} else {
		delete(s.continues, key)
	}
	return nil
}

// Continue has session go on once the PR n names lands (ATC-295, Nelson: "i don't mind if
// they feel like continuing, they can"): the session chooses it, so nothing is filed or
// approved. The PR must be one the session handed over and still in flight, so a continue
// never outlives what it was for (SES-465, Nelson: "let's just make it so the pr has to be
// named"). The session is woken once every PR it named has landed, with their release
// records together, and their work package is left open; that wake ends it. It says what
// the session will hear.
func (s *Store) Continue(session string, n records.Note) (string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	switch {
	case r == nil || !r.land:
		return "", errors.New("strip-owner isn't landing that PR: continue names a PR this session handed over, once it is open")
	case r.owner != session:
		return "", errors.New("that PR isn't this session's: continue names a PR this session handed over")
	case !r.inFlight():
		return "", errors.New("that PR has finished: its release record is on its work package")
	}
	if err := s.setContinue(r.Key(), true); err != nil {
		return "", err
	}
	return ContinueLine, nil
}

// ContinueLine is what a session that chose to continue on a PR hears it will get.
const ContinueLine = "strip-owner wakes this session once the PRs it named have all landed, with their release records together, and leaves their work package open. A PR it didn't name lands as any other, waking nobody."

// Continues says whether the PR n names has its session go on once it lands (the session
// chose to continue on it): the session is woken, and its window isn't alerted.
func (s *Store) Continues(n records.Note) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.continues[n.Key()]
}

// inFlight says r is handed over and hasn't finished: not landed yet, or landed and still
// on its way to delivered.
func (r *row) inFlight() bool {
	return r.land && (!r.Done() || r.delivering())
}

// ownsInFlight says session owns a PR still in flight. Callers hold mu.
func (s *Store) ownsInFlight(session string) bool {
	for _, r := range s.prs {
		if r.owner == session && r.inFlight() {
			return true
		}
	}
	return false
}

// AlertFor is the session whose window is alerted now the PR is delivered, "" for none:
// its owner, when the PR landed without waking it and was the owner's last PR in flight,
// so a session landing several is alerted once.
func (s *Store) AlertFor(n records.Note) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if r == nil || r.owner == "" || !r.land || r.State != "merged" || !r.delivery.Done || !r.delivery.Quiet || s.ownsInFlight(r.owner) {
		return ""
	}
	return r.owner
}

// ShowFor is the session whose window shows the PR's release record, and that record, now
// the PR is delivered without waking it ("" for none): every clean landing's, so Nelson
// sees the record in the window that opened the PR, as well as on its work package
// (SES-360). The window shows it and Claude isn't told; a session that continues hears
// the records in its wake instead (Next).
func (s *Store) ShowFor(n records.Note) (session, post string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if r == nil || r.owner == "" || !r.land || r.State != "merged" || !r.delivery.Done || !r.delivery.Quiet {
		return "", ""
	}
	return r.owner, s.finished(r)
}

// hear marks that session has heard the PR's problem, or that it finished.
func (r *row) hear(session string) {
	if r.told == nil {
		r.told = map[string]bool{}
	}
	r.told[session] = true
}

func (s *Store) writeLanding(r *row) error {
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if _, err := tx.Exec(`INSERT INTO landing (key, problem, problem_head) VALUES (?, ?, ?)
		ON CONFLICT (key) DO UPDATE SET problem = excluded.problem, problem_head = excluded.problem_head`,
		r.Key(), r.problem, r.problemHead); err != nil {
		return err
	}
	if _, err := tx.Exec(`DELETE FROM land_told WHERE key = ?`, r.Key()); err != nil {
		return err
	}
	for session := range r.told {
		if _, err := tx.Exec(`INSERT INTO land_told (key, session) VALUES (?, ?)`, r.Key(), session); err != nil {
			return err
		}
	}
	return tx.Commit()
}

// Hand marks a recorded PR for landing. The session handing it over, n.Session, owns it
// if nobody does.
func (s *Store) Hand(n records.Note) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if r == nil {
		return nil
	}
	if _, err := s.claim(r, n.Session); err != nil {
		return err
	}
	return s.mark(r)
}

// mark marks r for landing, the last in line, if it isn't already.
func (s *Store) mark(r *row) error {
	if r.land {
		return nil
	}
	r.land, r.handed = true, time.Now().UnixNano()
	if _, err := s.db.Exec(`INSERT OR REPLACE INTO land_order (key, handed) VALUES (?, ?)`, r.Key(), r.handed); err != nil {
		return err
	}
	if err := s.writeLanding(r); err != nil {
		return err
	}
	return s.writeDelivery(r)
}

// Front says whether a GitHub PR is next to land in its repo, which strip-owner lands
// (merge-queue keeps Forgejo's line): the earliest handed over of those still landing,
// leaving out any with a problem to fix, so one failure doesn't hold the line. Only the
// front is brought up to date with its base and merged, so one landing doesn't restart
// every other PR's CI.
func (s *Store) Front(n records.Note) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	me := s.prs[n.Key()]
	if me == nil || !me.land || me.Done() || me.problem != "" {
		return false
	}
	for _, r := range s.prs {
		if r == me || !r.land || r.Done() || r.problem != "" || r.Host != me.Host || r.Repo != me.Repo {
			continue
		}
		if r.before(me) {
			return false
		}
	}
	return true
}

// before says whether r was handed over ahead of o: the order PRs land in, and the one a
// session's hold names.
func (r *row) before(o *row) bool {
	return r.handed < o.handed || r.handed == o.handed && r.Key() < o.Key()
}

// Landing says whether a PR is marked for landing and not finished.
func (s *Store) Landing(n records.Note) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	return r != nil && r.land && !r.Done()
}

// Trouble records what stops a PR landing, "" for nothing, with the head it was found on,
// and says whether that is news. The same problem is told once; a new one, such as a fix
// that fails, is told.
func (s *Store) Trouble(n records.Note, problem, head string) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if problem == "" {
		head = ""
	}
	if r == nil || !r.land || r.problem == problem && r.problemHead == head {
		return false, nil
	}
	news := r.problem != problem
	r.problem, r.problemHead = problem, head
	if news {
		r.told = nil
	}
	return news, s.writeLanding(r)
}

// Problem is what stops a PR landing or delivering that its session is to hear, "" for
// nothing.
func (s *Store) Problem(n records.Note) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	if r := s.prs[n.Key()]; r != nil && r.land {
		return r.problem
	}
	return ""
}

// Quiet says the PR with key has nothing for its owner to hear under its own key: no
// problem, and not closed without landing; or it isn't landing at all. A landing is never
// told under the PR's key: it wakes nobody, or a session that continues hears it with its
// other PRs' in one wake (LandedKey).
func (s *Store) Quiet(key string) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[key]
	return r == nil || !r.land || r.problem == "" && r.State != "closed"
}

// Problem is a PR landing with something for its session to fix, found on Head.
type Problem struct {
	records.Note
	Head string
}

// Problems lists session's PRs landing with a problem found on a head.
func (s *Store) Problems(session string) []Problem {
	s.mu.Lock()
	defer s.mu.Unlock()
	var out []Problem
	for _, r := range s.prs {
		if r.owner == session && r.land && !r.Done() && r.problem != "" && r.problemHead != "" {
			out = append(out, Problem{r.Note, r.problemHead})
		}
	}
	return out
}

// Moot clears a PR's problem once its head is no longer the one the problem was found
// on: the session pushed past it, and what the new head has is for the next look to say.
// It says whether it cleared one.
func (s *Store) Moot(n records.Note, head string) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if r == nil || !r.land || r.Done() || r.problem == "" || r.problemHead == "" || r.problemHead == head {
		return false, nil
	}
	r.problem, r.problemHead, r.told = "", "", nil
	return true, s.writeLanding(r)
}

// finished is what a session hears of a PR that has no more to do: delivered, or
// closed without landing.
func (s *Store) finished(r *row) string {
	if r.State != "merged" {
		return records.NewNotice("Closed without landing", r.Title, r.URL).Text("state", r.State).String()
	}
	return r.delivery.Post(r.Note, s.usual, time.Now())
}

// Tell is something a session hasn't heard: a problem on a PR it owns, that PR closed
// without landing, its PRs all landed (a session that continues), the lines Nelson sent
// back from its card, or a grant's decision. strip-owner hands it to the session's window
// (owner.wakeAll), and only once the window has taken it is it marked heard (Told).
type Tell struct {
	Session string
	Text    string
	key     string // the PR it tells of
	problem string // the PR's problem it was made from
	done    bool   // the PR had finished
	// landed are the PRs whose release records it tells together, to a session that
	// continues once they have all landed; key is then LandedKey.
	landed []string
	asks   int64 // the newest ask it holds
	remote bool  // it tells a waiter of the PR, not its owner (wait.go)
	// approval says it tells of a grant's decision, key naming the request (approval.go).
	approval bool
}

// Asks says whether t holds lines sent back from the card.
func (t Tell) Asks() bool { return t.asks != 0 }

// Key is the PR t tells of, the approval (Approval.Key), or LandedKey for PRs landed
// together; "" for lines from the card.
func (t Tell) Key() string { return t.key }

// LandedKey is the key of the one wake that tells a session that continues its PRs have
// all landed.
const LandedKey = "landed"

// Next is the first thing session hasn't heard: lines sent back from its card, else a PR
// it owns that has a problem or closed without landing, else, once no PR it continues on
// is in flight, every one of those it hasn't heard land, in one wake,
// else a PR it waits on from outside that stalled or is over (wait.go), else a grant it
// asked for that was decided (approval.go). A clean landing is never told on its own
// (AGT-83). Nothing is marked heard until Told.
func (s *Store) Next(session string) (Tell, bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if text, last, err := s.asks(session); err != nil || last != 0 {
		return Tell{Session: session, Text: text, asks: last}, err == nil, err
	}
	var landed []*row
	flying := false
	for _, r := range s.prs {
		if r.owner != session || !r.land {
			continue
		}
		named := s.continues[r.Key()]
		flying = flying || named && r.inFlight()
		t := Tell{Session: session, key: r.Key(), problem: r.problem, done: r.Done()}
		switch {
		case r.problem != "" && !r.told[session]:
			t.Text = r.problem
			return t, true, nil
		case r.Done() && r.State != "merged" && !r.told[session]:
			t.Text = s.finished(r)
			return t, true, nil
		case r.Done() && !r.delivering() && !r.told[session] && named:
			landed = append(landed, r)
		}
	}
	if len(landed) > 0 && !flying {
		slices.SortFunc(landed, func(a, b *row) int {
			if a.before(b) {
				return -1
			}
			return 1
		})
		t := Tell{Session: session, key: LandedKey}
		posts := make([]string, 0, len(landed))
		for _, r := range landed {
			posts = append(posts, s.finished(r))
			t.landed = append(t.landed, r.Key())
		}
		t.Text = strings.Join(posts, "\n\n")
		return t, true, nil
	}
	if t, ok := s.remoteNext(session); ok {
		return t, true, nil
	}
	t, ok := s.approvalNext(session, time.Now())
	return t, ok, nil
}

// Told marks t heard by its session, once its window has taken it. A PR that moved on
// since, to another problem or to finished, stays unheard, so the session hears where it
// is now; Told says whether it marked anything.
func (s *Store) Told(t Tell) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if t.asks != 0 {
		_, err := s.db.Exec(`DELETE FROM ask WHERE session = ? AND id <= ?`, t.Session, t.asks)
		return err == nil, err
	}
	if t.remote {
		return s.remoteTold(t)
	}
	if t.approval {
		return s.approvalTold(t)
	}
	if t.landed != nil {
		return s.landedTold(t)
	}
	r := s.prs[t.key]
	if r == nil || r.owner != t.Session || !r.land || r.problem != t.problem || r.Done() != t.done || r.told[t.Session] {
		return false, nil
	}
	if t.done && t.problem == "" {
		r.problemHead = ""
	}
	r.hear(t.Session)
	if t.done && r.State != "merged" && s.continues[r.Key()] {
		// Closed without landing: a continue on it has nothing left to wait for.
		if err := s.setContinue(r.Key(), false); err != nil {
			return false, err
		}
	}
	return true, s.writeLanding(r)
}

// landedTold marks each PR t told of heard, and ends the continue on each: the session
// asked to hear it land once. Callers hold mu.
func (s *Store) landedTold(t Tell) (bool, error) {
	marked := false
	for _, key := range t.landed {
		r := s.prs[key]
		if r == nil || r.owner != t.Session || !r.land || r.problem != "" || r.State != "merged" || r.delivering() || r.told[t.Session] {
			continue
		}
		r.hear(t.Session)
		if err := s.writeLanding(r); err != nil {
			return marked, err
		}
		if err := s.setContinue(key, false); err != nil {
			return marked, err
		}
		marked = true
	}
	return marked, nil
}
