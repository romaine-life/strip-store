package stripstore

import (
	"cmp"
	"database/sql"
	"slices"
	"strings"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

const (
	timingSchema = `
CREATE TABLE IF NOT EXISTS timings (
	repo TEXT NOT NULL, name TEXT NOT NULL, source TEXT NOT NULL, seconds INTEGER NOT NULL,
	at INTEGER NOT NULL, PRIMARY KEY (repo, name, source));`
	// timingsKept is how many recent times "usual" is the median of.
	timingsKept = 20
	// timedEnough is how many whole PRs make a repo's times worth trusting.
	timedEnough = 5
)

// prColumns adds what a database made before checks were kept doesn't have.
func prColumns(db *sql.DB) error {
	rows, err := db.Query(`SELECT name FROM pragma_table_info('prs')`)
	if err != nil {
		return err
	}
	have := map[string]bool{}
	for rows.Next() {
		var name string
		if err := rows.Scan(&name); err != nil {
			rows.Close()
			return err
		}
		have[name] = true
	}
	rows.Close()
	for _, column := range []string{"head TEXT NOT NULL DEFAULT ''", "checks TEXT NOT NULL DEFAULT ''", "opened INTEGER NOT NULL DEFAULT 0", "merged INTEGER NOT NULL DEFAULT 0", "stages TEXT NOT NULL DEFAULT ''", "queue TEXT NOT NULL DEFAULT ''", "ahead TEXT NOT NULL DEFAULT ''"} {
		if !have[strings.Fields(column)[0]] {
			if _, err := db.Exec(`ALTER TABLE prs ADD COLUMN ` + column); err != nil {
				return err
			}
		}
	}
	return nil
}

func (s *Store) loadTimings() error {
	rows, err := s.db.Query(`SELECT repo, name, source, seconds, at FROM timings`)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var t records.Timing
		if err := rows.Scan(&t.Repo, &t.Name, &t.Source, &t.Seconds, &t.At); err != nil {
			return err
		}
		s.addTiming(t)
	}
	return rows.Err()
}

func (s *Store) addTiming(t records.Timing) {
	key := t.Repo + "\x00" + t.Name
	list := s.timings[key]
	if slices.ContainsFunc(list, func(o records.Timing) bool { return o.Source == t.Source }) {
		return
	}
	list = append(list, t)
	slices.SortFunc(list, func(a, b records.Timing) int { return cmp.Compare(b.At, a.At) })
	if len(list) > timingsKept {
		list = list[:timingsKept]
	}
	s.timings[key] = list
}

func writeTimings(tx *sql.Tx, times []records.Timing) error {
	for _, t := range times {
		if _, err := tx.Exec(`INSERT OR IGNORE INTO timings (repo, name, source, seconds, at) VALUES (?, ?, ?, ?, ?)`,
			t.Repo, t.Name, t.Source, t.Seconds, t.At); err != nil {
			return err
		}
		if _, err := tx.Exec(`DELETE FROM timings WHERE repo = ? AND name = ? AND rowid NOT IN
			(SELECT rowid FROM timings WHERE repo = ? AND name = ? ORDER BY at DESC LIMIT ?)`,
			t.Repo, t.Name, t.Repo, t.Name, timingsKept); err != nil {
			return err
		}
	}
	return nil
}

// AddTimings saves times, ones already held counting once.
func (s *Store) AddTimings(times []records.Timing) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if err := writeTimings(tx, times); err != nil {
		return err
	}
	if err := tx.Commit(); err != nil {
		return err
	}
	for _, t := range times {
		s.addTiming(t)
	}
	return nil
}

// Timed is whether the store holds enough whole PRs' times on repo to go on.
func (s *Store) Timed(repo string) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	return len(s.timings[repo+"\x00"+records.WholePR]) >= timedEnough
}

// usual is the median of name's recent times on repo, 0 with none.
func (s *Store) usual(repo, name string) int64 {
	list := s.timings[repo+"\x00"+name]
	if len(list) == 0 {
		return 0
	}
	seconds := make([]int64, len(list))
	for i, t := range list {
		seconds[i] = t.Seconds
	}
	slices.Sort(seconds)
	return seconds[len(seconds)/2]
}
