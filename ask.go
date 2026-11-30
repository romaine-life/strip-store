package stripstore

import (
	"strings"
)

// An ask is what Nelson sends a session from its supervisor card. It waits here until
// strip-owner has handed it to the session's window (Store.Next, Store.Told), whose host
// sends it once the turn running ends: delivered mid-turn it would arrive as a tool's
// output, which the session rightly refuses to follow.

const askSchema = `
CREATE TABLE IF NOT EXISTS ask (
	id INTEGER PRIMARY KEY AUTOINCREMENT, session TEXT NOT NULL, text TEXT NOT NULL);`

// Ask keeps text for session.
func (s *Store) Ask(session, text string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, err := s.db.Exec(`INSERT INTO ask (session, text) VALUES (?, ?)`, session, text)
	return err
}

// asks is everything waiting for session, and the newest one's id; 0 for none. Callers
// hold mu.
func (s *Store) asks(session string) (string, int64, error) {
	rows, err := s.db.Query(`SELECT id, text FROM ask WHERE session = ? ORDER BY id`, session)
	if err != nil {
		return "", 0, err
	}
	defer rows.Close()
	var asks []string
	var last int64
	for rows.Next() {
		var text string
		if err := rows.Scan(&last, &text); err != nil {
			return "", 0, err
		}
		asks = append(asks, text)
	}
	return strings.Join(asks, "\n\n"), last, rows.Err()
}
