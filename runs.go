package stripstore

import (
	"database/sql"
	"errors"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// Runs are the workflow runs pr-events has told of (AGT-44): each run event carries its
// run, so strip-owner keeps what it said and answers a delivery's or a PR read's question
// about a run from here instead of asking Forgejo. A run is kept by its repo and number,
// with the commit it ran on, when it was first heard of, and when it started and stopped
// by the events' publish times.
//
// What is kept is only as complete as the events applied: RunsFrom is the time from which
// every event has been, set when a connection had to catch up by reading (a gap), so a
// question reaching back before it is asked of Forgejo.

const runsSchema = `
CREATE TABLE IF NOT EXISTS runs (
	repo TEXT NOT NULL, number INTEGER NOT NULL, id INTEGER NOT NULL, workflow TEXT NOT NULL,
	event TEXT NOT NULL, status TEXT NOT NULL, first TEXT NOT NULL, sha TEXT NOT NULL,
	seen INTEGER NOT NULL, started INTEGER NOT NULL, stopped INTEGER NOT NULL,
	PRIMARY KEY (repo, number));
CREATE INDEX IF NOT EXISTS runs_sha ON runs (repo, sha);
CREATE TABLE IF NOT EXISTS stream_meta (key TEXT PRIMARY KEY, value INTEGER NOT NULL);`

// runsKept is how long a run is kept after it was first heard of: ntfy's cache, past which
// no replay could reach it either.
const runsKept = 30 * 24 * time.Hour

// Run is a run as its events told it.
type Run struct {
	Repo     string
	Number   int
	ID       int64
	Workflow string
	Event    string
	Status   string
	First    string // the status its first event said
	SHA      string
	Seen     int64 // when its first event was sent
	Started  int64 // when an event first said it was running
	Stopped  int64 // when an event first said it was over
}

// Over says the run has finished.
func (r Run) Over() bool { return RunOver(r.Status) }

// Whole says every event of the run was heard: its first said it was waiting to start, as
// a new run's does. One first heard of mid-way, after a gap, may have started earlier than
// its times say, and was created before it was seen.
func (r Run) Whole() bool { return r.First == "waiting" || r.First == "blocked" }

// RunOver says a run or job status is a finished one.
func RunOver(status string) bool {
	switch status {
	case "success", "failure", "cancelled", "skipped":
		return true
	}
	return false
}

// PutRun keeps what a run event says of its run, sent at at, and returns the run as kept.
func (s *Store) PutRun(repo, sha string, e records.RunEvent, at int64) (Run, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r, found, err := s.run(repo, e.Number)
	if err != nil {
		return r, err
	}
	if !found {
		r = Run{Repo: repo, Number: e.Number, Seen: at, First: e.Status}
	}
	r.ID, r.Workflow, r.Event, r.Status = e.ID, e.Workflow, e.Event, e.Status
	if sha != "" {
		r.SHA = sha
	}
	switch {
	case e.Status == "running" && r.Started == 0:
		r.Started = at
	case RunOver(e.Status) && r.Stopped == 0:
		r.Stopped = at
		if r.Started == 0 && e.Status != "skipped" {
			r.Started = at
		}
	case !RunOver(e.Status):
		// Run again: a rerun goes back to waiting or running.
		r.Stopped = 0
	}
	_, err = s.db.Exec(`INSERT INTO runs (repo, number, id, workflow, event, status, first, sha, seen, started, stopped)
		VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
		ON CONFLICT (repo, number) DO UPDATE SET id = excluded.id, workflow = excluded.workflow,
			event = excluded.event, status = excluded.status, sha = excluded.sha,
			started = excluded.started, stopped = excluded.stopped`,
		r.Repo, r.Number, r.ID, r.Workflow, r.Event, r.Status, r.First, r.SHA, r.Seen, r.Started, r.Stopped)
	if err == nil && !found {
		_, err = s.db.Exec(`DELETE FROM runs WHERE seen < ?`, at-int64(runsKept.Seconds()))
	}
	return r, err
}

func (s *Store) run(repo string, number int) (Run, bool, error) {
	r := Run{Repo: repo, Number: number}
	err := s.db.QueryRow(`SELECT id, workflow, event, status, first, sha, seen, started, stopped FROM runs WHERE repo = ? AND number = ?`, repo, number).
		Scan(&r.ID, &r.Workflow, &r.Event, &r.Status, &r.First, &r.SHA, &r.Seen, &r.Started, &r.Stopped)
	if errors.Is(err, sql.ErrNoRows) {
		return r, false, nil
	}
	return r, err == nil, err
}

// KnownRun is the run numbered number in repo, when every event of it has been applied:
// heard of whole, since RunsFrom, so nothing it said can have been missed.
func (s *Store) KnownRun(repo string, number int) (Run, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r, found, err := s.run(repo, number)
	if err != nil || !found || !r.Whole() || r.Seen < s.runsFrom() {
		return Run{}, false
	}
	return r, true
}

// RunsOn are the runs heard of on sha in repo, and whether that is all of them: true when
// every event since since has been applied, so a run on sha created after since is here.
func (s *Store) RunsOn(repo, sha string, since int64) ([]Run, bool) {
	return s.runsWhere(`repo = ? AND sha = ?`, since, repo, sha)
}

// RunsOf are the runs of workflow in repo first heard of at or after since, newest first,
// and whether that is all of them (RunsOn).
// A run not heard of whole is left out: it was created before it was first seen, maybe
// before since.
func (s *Store) RunsOf(repo, workflow string, since int64) ([]Run, bool) {
	all, complete := s.runsWhere(`repo = ? AND workflow = ? AND seen >= ?`, since, repo, workflow, since)
	var whole []Run
	for _, r := range all {
		if r.Whole() {
			whole = append(whole, r)
		}
	}
	return whole, complete
}

func (s *Store) runsWhere(cond string, since int64, args ...any) ([]Run, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	complete := s.runsFrom() <= since
	rows, err := s.db.Query(`SELECT repo, number, id, workflow, event, status, first, sha, seen, started, stopped FROM runs WHERE `+cond+` ORDER BY number DESC`, args...)
	if err != nil {
		return nil, false
	}
	defer rows.Close()
	var out []Run
	for rows.Next() {
		var r Run
		if err := rows.Scan(&r.Repo, &r.Number, &r.ID, &r.Workflow, &r.Event, &r.Status, &r.First, &r.SHA, &r.Seen, &r.Started, &r.Stopped); err != nil {
			return nil, false
		}
		out = append(out, r)
	}
	return out, complete && rows.Err() == nil
}

// SetRunsFrom says every event from at on has been applied, after a gap before it.
func (s *Store) SetRunsFrom(at int64) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, err := s.db.Exec(`INSERT INTO stream_meta (key, value) VALUES ('runs_from', ?)
		ON CONFLICT (key) DO UPDATE SET value = excluded.value`, at)
	return err
}

// runsFrom is RunsFrom's time; with none set, nothing is known to be complete.
func (s *Store) runsFrom() int64 {
	var at int64
	if err := s.db.QueryRow(`SELECT value FROM stream_meta WHERE key = 'runs_from'`).Scan(&at); err != nil {
		return 1<<62 - 1
	}
	return at
}
