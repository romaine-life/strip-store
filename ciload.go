package stripstore

import (
	"database/sql"
	"encoding/json"
	"errors"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// The CI load is how much of Forgejo's CI is running and waiting, and which PRs wait in
// merge-queue's line (AGT-43). It is the home Forgejo's, not a conversation's, so every
// strip shows the same one. strip-owner keeps it from events (AGT-44): each job's event
// puts the job in the set, by its id, while it waits for a runner or runs, and takes it out
// once it is blocked on its needs or over, or once its run's event says the run is over
// (Forgejo doesn't always send a job's own last event); a job waits from the time of the
// event that said it waits. It is read whole from Forgejo only when events can't say what was missed (a
// connection with no cursor to replay from, or none kept yet). Kept here, a restart draws
// it at once and a wait goes on counting from when it began.

const ciLoadSchema = `
CREATE TABLE IF NOT EXISTS ci_load (
	id INTEGER PRIMARY KEY CHECK (id = 1), reading BLOB NOT NULL);`

// SetCILoad keeps l as the newest reading.
func (s *Store) SetCILoad(l records.CILoad) error {
	data, err := json.Marshal(l)
	if err != nil {
		return err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	if _, err := s.db.Exec(`INSERT INTO ci_load (id, reading) VALUES (1, ?)
		ON CONFLICT (id) DO UPDATE SET reading = excluded.reading`, data); err != nil {
		return err
	}
	s.ciLoad = &l
	return nil
}

// CILoad is the newest reading, if there is one.
func (s *Store) CILoad() (records.CILoad, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.ciLoad == nil {
		return records.CILoad{}, false
	}
	return *s.ciLoad, true
}

func (s *Store) loadCILoad() error {
	var data []byte
	err := s.db.QueryRow(`SELECT reading FROM ci_load WHERE id = 1`).Scan(&data)
	if err != nil {
		if errors.Is(err, sql.ErrNoRows) {
			return nil
		}
		return err
	}
	var l records.CILoad
	if err := json.Unmarshal(data, &l); err != nil {
		return err
	}
	s.ciLoad = &l
	return nil
}
