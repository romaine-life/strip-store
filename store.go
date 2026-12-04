package stripstore

import (
	"cmp"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"slices"
	"sync"

	"forgejo.romaine.life/romaine-life/strip-protocol"
	_ "modernc.org/sqlite"
)

const schema = `
CREATE TABLE IF NOT EXISTS prs (
	key TEXT PRIMARY KEY, host TEXT NOT NULL, repo TEXT NOT NULL, number INTEGER NOT NULL,
	title TEXT NOT NULL, url TEXT NOT NULL, state TEXT NOT NULL, detail TEXT NOT NULL,
	updated INTEGER NOT NULL, stale INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS links (
	key TEXT NOT NULL, session TEXT NOT NULL, pane TEXT NOT NULL, PRIMARY KEY (key, session));
CREATE TABLE IF NOT EXISTS history (
	session TEXT NOT NULL, updated INTEGER NOT NULL, state TEXT NOT NULL, detail TEXT NOT NULL,
	repo TEXT NOT NULL, number INTEGER NOT NULL, url TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS history_session ON history (session);
CREATE TABLE IF NOT EXISTS conversations (id TEXT PRIMARY KEY, version INTEGER NOT NULL, state BLOB NOT NULL);`

// historyKept is how many PR changes a conversation keeps, as many as the panel lists.
const historyKept = 300

type row struct {
	records.Note
	stale bool
	links map[string]string // session to pane

	land    bool   // handed over: merge-queue or, on GitHub, strip-owner lands it
	problem string // what stops it landing
	// problemHead is the head problem was found on, "" for one about no head, such as a
	// delivery's. A push past it makes the problem moot (Store.Moot).
	problemHead string
	told        map[string]bool // the sessions that have heard problem, or that it finished
	handed      int64           // when it was handed over, its place in the line
	owner       string          // the one session that hears its landing (own.go)
	// waiters are the sessions waiting on it from outside, each with the problem it last
	// heard (wait.go, AGT-59).
	waiters map[string]string
	// delivery is how far a merged PR handed over has come since (deliver.go).
	delivery records.Delivery
}

type conversation struct {
	version int64
	state   []byte
}

// Store is the state in memory, every change written through before it is answered.
type Store struct {
	mu            sync.Mutex
	db            *sql.DB
	prs           map[string]*row
	history       map[string][]records.Note
	conversations map[string]conversation
	continues     map[string]bool // sessions that go on after their PRs land (land.go)
	timings       map[string][]records.Timing
	accounts      map[string]records.AccountReading // the newest reading of each provider's limits
	ciLoad        *records.CILoad                   // the newest reading of Forgejo's CI load
	approvals     map[string]*approval              // the grants sessions asked Nelson for, by Key (approval.go)
}

// Open loads the database at path, making it the first time.
func Open(path string) (*Store, error) {
	db, err := sql.Open("sqlite", "file:"+path+"?_pragma=journal_mode(WAL)&_pragma=synchronous(NORMAL)&_pragma=busy_timeout(5000)")
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(1)
	s := &Store{db: db, prs: map[string]*row{}, history: map[string][]records.Note{}, conversations: map[string]conversation{}, continues: map[string]bool{}, timings: map[string][]records.Timing{}, accounts: map[string]records.AccountReading{}, approvals: map[string]*approval{}}
	if _, err = db.Exec(schema + landSchema + askSchema + timingSchema + accountSchema + cursorSchema + runsSchema + ciLoadSchema + waitSchema + approvalSchema + ticketSchema); err == nil {
		err = prColumns(db)
	}
	if err == nil {
		err = approvalColumns(db)
	}
	if err == nil {
		err = s.load()
	}
	if err == nil {
		err = s.loadTimings()
	}
	if err == nil {
		err = s.loadLanding()
	}
	if err == nil {
		err = s.loadOwners()
	}
	if err == nil {
		err = s.loadWaiters()
	}
	if err == nil {
		err = s.loadApprovals()
	}
	if err == nil {
		err = s.loadAccounts()
	}
	if err == nil {
		err = s.loadCILoad()
	}
	if err != nil {
		db.Close()
		return nil, fmt.Errorf("opening %s: %w", path, err)
	}
	return s, nil
}

func (s *Store) Close() error { return s.db.Close() }

func (s *Store) load() error {
	rows, err := s.db.Query(`SELECT host, repo, number, title, url, state, detail, updated, stale, head, checks, opened, merged, stages, queue, ahead FROM prs`)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		r := &row{links: map[string]string{}}
		var checks, stages string
		if err := rows.Scan(&r.Host, &r.Repo, &r.Number, &r.Title, &r.URL, &r.State, &r.Detail, &r.Updated, &r.stale, &r.Head, &checks, &r.Opened, &r.Merged, &stages, &r.Queue, &r.Ahead); err != nil {
			return err
		}
		if checks != "" {
			if err := json.Unmarshal([]byte(checks), &r.Checks); err != nil {
				return err
			}
		}
		if stages != "" {
			var st stageTimes
			if err := json.Unmarshal([]byte(stages), &st); err != nil {
				return err
			}
			st.put(&r.Note)
		}
		s.prs[r.Key()] = r
	}
	if err := rows.Err(); err != nil {
		return err
	}
	links, err := s.db.Query(`SELECT key, session, pane FROM links`)
	if err != nil {
		return err
	}
	defer links.Close()
	for links.Next() {
		var key, session, pane string
		if err := links.Scan(&key, &session, &pane); err != nil {
			return err
		}
		if r := s.prs[key]; r != nil {
			r.links[session] = pane
		}
	}
	if err := links.Err(); err != nil {
		return err
	}
	history, err := s.db.Query(`SELECT session, updated, state, detail, repo, number, url FROM history ORDER BY rowid`)
	if err != nil {
		return err
	}
	defer history.Close()
	for history.Next() {
		var n records.Note
		if err := history.Scan(&n.Session, &n.Updated, &n.State, &n.Detail, &n.Repo, &n.Number, &n.URL); err != nil {
			return err
		}
		s.history[n.Session] = append(s.history[n.Session], n)
	}
	if err := history.Err(); err != nil {
		return err
	}
	conversations, err := s.db.Query(`SELECT id, version, state FROM conversations`)
	if err != nil {
		return err
	}
	defer conversations.Close()
	for conversations.Next() {
		var id string
		var c conversation
		if err := conversations.Scan(&id, &c.version, &c.state); err != nil {
			return err
		}
		s.conversations[id] = c
	}
	return conversations.Err()
}

func writeRow(tx *sql.Tx, r *row) error {
	checks, err := json.Marshal(r.Checks)
	if err != nil {
		return err
	}
	stages, err := json.Marshal(stagesOf(r.Note))
	if err != nil {
		return err
	}
	_, err = tx.Exec(`INSERT INTO prs (key, host, repo, number, title, url, state, detail, updated, stale, head, checks, opened, merged, stages, queue, ahead)
		VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
		ON CONFLICT (key) DO UPDATE SET title = excluded.title, url = excluded.url, state = excluded.state,
		detail = excluded.detail, updated = excluded.updated, stale = excluded.stale, head = excluded.head,
		checks = excluded.checks, opened = excluded.opened, merged = excluded.merged, stages = excluded.stages,
		queue = excluded.queue, ahead = excluded.ahead`,
		r.Key(), r.Host, r.Repo, r.Number, r.Title, r.URL, r.State, r.Detail, r.Updated, r.stale, r.Head, string(checks), r.Opened, r.Merged, string(stages), r.Queue, r.Ahead)
	return err
}

func writeLink(tx *sql.Tx, key, session, pane string) error {
	_, err := tx.Exec(`INSERT INTO links (key, session, pane) VALUES (?, ?, ?)
		ON CONFLICT (key, session) DO UPDATE SET pane = excluded.pane`, key, session, pane)
	return err
}

func writeHistory(tx *sql.Tx, session string, n records.Note) error {
	_, err := tx.Exec(`INSERT INTO history (session, updated, state, detail, repo, number, url) VALUES (?, ?, ?, ?, ?, ?, ?)`,
		session, n.Updated, n.State, n.Detail, n.Repo, n.Number, n.URL)
	return err
}

func trimHistory(tx *sql.Tx, session string) error {
	_, err := tx.Exec(`DELETE FROM history WHERE session = ? AND rowid NOT IN
		(SELECT rowid FROM history WHERE session = ? ORDER BY rowid DESC LIMIT ?)`, session, session, historyKept)
	return err
}

func (s *Store) remember(session string, n records.Note) {
	n.Session = session
	list := append(s.history[session], n)
	if len(list) > historyKept {
		list = list[len(list)-historyKept:]
	}
	s.history[session] = list
}

// Note records a tool's decision and says whether anything the strip shows changed. A
// PR is every linked conversation's, so a second session reading it takes it from
// nobody. Updated is when a conversation last touched it, which orders its rows and
// decides whether a dismissal stands, so a read with no session leaves it alone: the
// owner reading a PR must neither reshuffle the strip nor bring back a dismissed row.
func (s *Store) Note(n records.Note) (bool, error) {
	if n.URL == "" {
		return false, errors.New("a PR record needs its URL")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	key := n.Key()
	r := s.prs[key]
	if r == nil {
		r = &row{links: map[string]string{}}
	}
	if n.Head == "" {
		n.Head, n.Checks, n.Opened, n.Merged, n.Queue, n.Ahead = r.Head, r.Checks, r.Opened, r.Merged, r.Queue, r.Ahead
		stagesOf(r.Note).put(&n)
	}
	news := r.URL == "" || r.State != n.State || r.Detail != n.Detail
	changed := news || r.Title != n.Title || !slices.Equal(r.Checks, n.Checks) || stagesOf(r.Note) != stagesOf(n) || r.Queue != n.Queue || r.Ahead != n.Ahead
	pane, linked := r.links[n.Session]
	newLink := n.Session != "" && (!linked || pane != n.Pane)
	next := row{Note: n, links: r.links, land: r.land, problem: r.problem, told: r.told, handed: r.handed, owner: r.owner, waiters: r.waiters, delivery: r.delivery}
	// What stopped a PR landing is moot once it is merged or closed: from there its
	// session hears where its delivery stands, or that it closed.
	finished := r.land && !r.Done() && n.Done()
	if finished {
		next.problem, next.told = "", nil
	}
	if n.Session == "" && r.URL != "" {
		next.Updated = r.Updated
	}
	var tell []string
	if news {
		for session := range r.links {
			tell = append(tell, session)
		}
	}
	if n.Session != "" && !linked {
		tell = append(tell, n.Session)
	}
	next.Session, next.Pane = "", ""
	tx, err := s.db.Begin()
	if err != nil {
		return false, err
	}
	defer tx.Rollback()
	if err := writeRow(tx, &next); err != nil {
		return false, err
	}
	if newLink {
		if err := writeLink(tx, key, n.Session, n.Pane); err != nil {
			return false, err
		}
	}
	event := next.Note
	event.Updated = n.Updated
	for _, session := range tell {
		if err := writeHistory(tx, session, event); err != nil {
			return false, err
		}
		if err := trimHistory(tx, session); err != nil {
			return false, err
		}
	}
	times := records.Finished(event)
	if err := writeTimings(tx, times); err != nil {
		return false, err
	}
	if err := tx.Commit(); err != nil {
		return false, err
	}
	for _, t := range times {
		s.addTiming(t)
	}
	if newLink {
		next.links[n.Session] = n.Pane
	}
	*r = next
	s.prs[key] = r
	for _, session := range tell {
		s.remember(session, event)
	}
	if finished {
		if err := s.writeLanding(r); err != nil {
			return false, err
		}
		if err := s.writeDelivery(r); err != nil {
			return false, err
		}
	}
	return changed || newLink, nil
}

// Conversation is id's saved state, with the PRs and history of its session.
func (s *Store) Conversation(id, session string) records.Conversation {
	s.mu.Lock()
	defer s.mu.Unlock()
	c := s.conversations[id]
	out := records.Conversation{Version: c.version, State: c.state, History: slices.Clone(s.history[session])}
	for _, r := range s.prs {
		if pane, ok := r.links[session]; ok {
			n := s.view(r)
			n.Session, n.Pane = session, pane
			out.PRs = append(out.PRs, n)
		}
	}
	slices.SortFunc(out.PRs, func(a, b records.Note) int { return cmp.Compare(b.Updated, a.Updated) })
	return out
}

// view is a PR as a conversation's strip shows it: its note with its usual times, its
// delivery, what stops it landing and the steps it has still to go through.
func (s *Store) view(r *row) records.Note {
	n := s.noted(r)
	n.ToCome = s.toCome(r, n)
	return n
}

// noted is view but for the steps to come.
func (s *Store) noted(r *row) records.Note {
	n := r.Note
	n.Usual = s.usual(n.Repo, records.WholePR)
	n.UsualCI, n.UsualRelease, n.UsualTotal = s.usual(n.Repo, records.StageCI), s.usual(n.Repo, records.StageRelease), s.usual(n.Repo, records.StageTotal)
	if r.delivering() {
		n.Delivery, n.DeliveryStage = r.delivery.Doing(s.usual), r.delivery.Stage()
		n.DeliveryStep, n.DeliverySubject, n.DeliveryUsual, n.DeliveryLate = r.delivery.Now(s.usual)
	}
	n.Delivered = r.land && r.State == "merged" && r.delivery.Done
	if r.land {
		n.Problem = r.problem
	}
	n.Checks = slices.Clone(n.Checks)
	for i, c := range n.Checks {
		n.Checks[i].Usual = s.usual(n.Repo, c.Name)
	}
	return n
}

// PR is the PR at url as a strip shows it, whichever conversation holds it, if any: the
// side panel shows one outside its own conversation, such as the PR ahead of its own in
// merge-queue's line.
func (s *Store) PR(url string) (records.Note, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for _, r := range s.prs {
		if r.URL == url {
			return s.view(r), true
		}
	}
	return records.Note{}, false
}

// Save replaces id's state if nobody saved since version was read, and says whether it
// did.
func (s *Store) Save(id string, version int64, state []byte) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.conversations[id].version != version {
		return false, nil
	}
	next := conversation{version + 1, state}
	if _, err := s.db.Exec(`INSERT INTO conversations (id, version, state) VALUES (?, ?, ?)
		ON CONFLICT (id) DO UPDATE SET version = excluded.version, state = excluded.state`, id, next.version, next.state); err != nil {
		return false, err
	}
	s.conversations[id] = next
	return true, nil
}

// States is every conversation's saved state, by its id.
func (s *Store) States() map[string][]byte {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make(map[string][]byte, len(s.conversations))
	for id, c := range s.conversations {
		out[id] = c.state
	}
	return out
}

// Rewrite passes every conversation's state to change and saves each one it changes, as
// Save would, so a tool saving from what it read before sees it moved on. It says whether
// it changed any.
func (s *Store) Rewrite(change func(id string, state []byte) ([]byte, bool)) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	any := false
	for id, c := range s.conversations {
		state, changed := change(id, c.state)
		if !changed {
			continue
		}
		next := conversation{c.version + 1, state}
		if _, err := s.db.Exec(`UPDATE conversations SET version = ?, state = ? WHERE id = ?`, next.version, next.state, id); err != nil {
			return any, err
		}
		s.conversations[id] = next
		any = true
	}
	return any, nil
}

// OpenPR is one unfinished PR and the sessions holding it.
type OpenPR struct {
	records.Note
	Stale    bool
	Land     bool
	Sessions []string
}

// Unfinished lists every PR still open as far as the records know.
func (s *Store) Unfinished() []OpenPR {
	s.mu.Lock()
	defer s.mu.Unlock()
	var out []OpenPR
	for _, r := range s.prs {
		if r.Done() && !r.Releasing() {
			continue
		}
		o := OpenPR{Note: r.Note, Stale: r.stale, Land: r.land}
		for session := range r.links {
			o.Sessions = append(o.Sessions, session)
		}
		out = append(out, o)
	}
	return out
}

// SetStale marks whether a PR's saved state may be out of date. The state stays until
// a fresh read replaces it.
func (s *Store) SetStale(n records.Note, stale bool) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if r == nil || r.stale == stale {
		return nil
	}
	if _, err := s.db.Exec(`UPDATE prs SET stale = ? WHERE key = ?`, stale, n.Key()); err != nil {
		return err
	}
	r.stale = stale
	return nil
}
