package stripstore

import (
	"database/sql"
	"errors"
)

// A stream cursor is the last ntfy message strip-owner applied from a topic: its id and
// publish time (Unix seconds). A reconnect asks ntfy for what came after it, so an event
// missed while asleep or disconnected is replayed rather than made up for by reading
// Forgejo again (AGT-44).

const cursorSchema = `
CREATE TABLE IF NOT EXISTS stream_cursor (
	topic TEXT PRIMARY KEY, id TEXT NOT NULL, time INTEGER NOT NULL);`

// Cursor is a topic's last applied message.
type Cursor struct {
	ID   string `json:"id"`
	Time int64  `json:"time"`
}

// SetCursor keeps c as topic's last applied message.
func (s *Store) SetCursor(topic string, c Cursor) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, err := s.db.Exec(`INSERT INTO stream_cursor (topic, id, time) VALUES (?, ?, ?)
		ON CONFLICT (topic) DO UPDATE SET id = excluded.id, time = excluded.time`, topic, c.ID, c.Time)
	return err
}

// Cursor is topic's last applied message, if one is kept.
func (s *Store) Cursor(topic string) (Cursor, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	var c Cursor
	err := s.db.QueryRow(`SELECT id, time FROM stream_cursor WHERE topic = ?`, topic).Scan(&c.ID, &c.Time)
	if errors.Is(err, sql.ErrNoRows) || err != nil {
		return Cursor{}, false
	}
	return c, true
}

// DropCursor forgets topic's cursor, so the next connection catches up by reading.
func (s *Store) DropCursor(topic string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, err := s.db.Exec(`DELETE FROM stream_cursor WHERE topic = ?`, topic)
	return err
}
