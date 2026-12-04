package stripstore

import (
	"database/sql"
	"errors"
	"fmt"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// A PR's landing has one owner at a time (AGT-37): the session that opened it, or, for one
// opened outside the tools, the first session to hand it over. Only the owner hears what
// stops it landing and that it was delivered, is held while it lands, and has its window
// alerted for it. Reading a PR, or handing over one already owned, links it to the strip
// and nothing more. The owner can give it to another session, or free it for the next
// session to hand it over; no other session can take it.

const ownSchema = `CREATE TABLE IF NOT EXISTS land_owner (key TEXT PRIMARY KEY, session TEXT NOT NULL);`

// loadOwners reads each PR's owner. A database from before owners has none, so the first
// time each PR handed over gets the session that handed it over, the earliest of its
// history's "handed over", or its one linked session; one with neither keeps none.
func (s *Store) loadOwners() error {
	var have int
	if err := s.db.QueryRow(`SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = 'land_owner'`).Scan(&have); err != nil {
		return err
	}
	if _, err := s.db.Exec(ownSchema); err != nil {
		return err
	}
	if have == 0 {
		if err := s.firstOwners(); err != nil {
			return err
		}
	}
	rows, err := s.db.Query(`SELECT key, session FROM land_owner`)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var key, session string
		if err := rows.Scan(&key, &session); err != nil {
			return err
		}
		if r := s.prs[key]; r != nil {
			r.owner = session
		}
	}
	return rows.Err()
}

func (s *Store) firstOwners() error {
	handed := map[string]string{}
	rows, err := s.db.Query(`SELECT session, url FROM history WHERE detail = 'handed over' ORDER BY rowid`)
	if err != nil {
		return err
	}
	for rows.Next() {
		var session, url string
		if err := rows.Scan(&session, &url); err != nil {
			rows.Close()
			return err
		}
		if handed[url] == "" {
			handed[url] = session
		}
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		return err
	}
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	for key, r := range s.prs {
		if !r.land {
			continue
		}
		owner := handed[r.URL]
		if _, linked := r.links[owner]; !linked {
			owner = ""
		}
		if owner == "" && len(r.links) == 1 {
			for session := range r.links {
				owner = session
			}
		}
		if owner != "" {
			if err := writeOwner(tx, key, owner); err != nil {
				return err
			}
		}
	}
	return tx.Commit()
}

func writeOwner(tx *sql.Tx, key, session string) error {
	if session == "" {
		_, err := tx.Exec(`DELETE FROM land_owner WHERE key = ?`, key)
		return err
	}
	_, err := tx.Exec(`INSERT INTO land_owner (key, session) VALUES (?, ?)
		ON CONFLICT (key) DO UPDATE SET session = excluded.session`, key, session)
	return err
}

// claim makes session the owner of a PR nobody owns, and says whether it did.
func (s *Store) claim(r *row, session string) (bool, error) {
	if session == "" || r.owner != "" {
		return false, nil
	}
	tx, err := s.db.Begin()
	if err != nil {
		return false, err
	}
	defer tx.Rollback()
	if err := writeOwner(tx, r.Key(), session); err != nil {
		return false, err
	}
	if err := tx.Commit(); err != nil {
		return false, err
	}
	r.owner = session
	return true, nil
}

// Own makes session the owner of a recorded PR nobody owns: the session that opened it.
func (s *Store) Own(n records.Note, session string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	if r == nil {
		return errors.New(n.Key() + " isn't recorded")
	}
	_, err := s.claim(r, session)
	return err
}

// Owner is the session that owns a PR's landing, "" for none.
func (s *Store) Owner(n records.Note) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	if r := s.prs[n.Key()]; r != nil {
		return r.owner
	}
	return ""
}

// Give hands a PR's landing from its owner to another session, linking it there so its
// strip shows it, or with to "" frees it for the next session to hand it over. The new
// owner hears what the PR has for it that it hasn't heard. Only the owner can give it.
func (s *Store) Give(n records.Note, from, to string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.prs[n.Key()]
	switch {
	case r == nil:
		return fmt.Errorf("%s isn't recorded here", n.Key())
	case r.owner == "":
		return fmt.Errorf("nobody owns %s: the next session to hand it over will", n.Key())
	case r.owner != from:
		return fmt.Errorf("session %s owns %s, and only it can give it up", r.owner, n.Key())
	}
	tx, err := s.db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if err := writeOwner(tx, r.Key(), to); err != nil {
		return err
	}
	_, linked := r.links[to]
	if to != "" && !linked {
		if err := writeLink(tx, r.Key(), to, ""); err != nil {
			return err
		}
	}
	if err := tx.Commit(); err != nil {
		return err
	}
	r.owner = to
	if to != "" && !linked {
		r.links[to] = ""
	}
	// A continue on it was the giver's choice, not the new owner's (SES-465).
	return s.setContinue(r.Key(), false)
}
