package stripstore

import (
	"path"
	"regexp"
	"strings"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// A PR delivered cleanly wakes nobody (AGT-83): its session handed it off with its notes
// already on the work package its description links, so strip-owner puts the release
// record there instead, as a comment, and closes the work package once none of the PRs
// linking it is still in flight. One whose session continues (it chose to, ATC-295)
// is commented on and left open, the session's to close. A record is kept here
// from the moment the PR is delivered until both are done, so a write OpenProject refused,
// or a restart, leaves it to be tried again (owner/tickets.go).

const ticketSchema = `CREATE TABLE IF NOT EXISTS ticket_records (
	key TEXT PRIMARY KEY, ticket TEXT NOT NULL, text TEXT NOT NULL, close INTEGER NOT NULL,
	commented INTEGER NOT NULL DEFAULT 0);`

// TicketRecord is a delivered PR's release record still to go on its work package: Key
// the PR's, Ticket the work package's URL, Text the comment, Close whether the work
// package is closed after it (when none of its PRs is in flight), and Commented whether
// the comment is on it already.
type TicketRecord struct {
	Key, Ticket, Text string
	Close, Commented  bool
}

// ID is the work package's project-based ID, as its URL ends.
func (t TicketRecord) ID() string { return path.Base(t.Ticket) }

// htmlComment is a line holding only an HTML comment, which at-claude reads as a layout
// mark (`<!-- side-by-side -->`, `<!-- for-claude -->`) and OpenProject has no use for.
var htmlComment = regexp.MustCompile(`(?m)^<!--.*-->\n?`)

// ticketText is a release record as it goes on a work package: the post Nelson reads,
// without at-claude's layout marks. What follows its for-claude line is the session's
// (how each step works, what another program said), so it stays off the work package,
// where Nelson reads it with no click to keep it behind (SO-12).
func ticketText(post string) string {
	post, _, _ = strings.Cut(post, records.ForClaude)
	return strings.TrimSpace(htmlComment.ReplaceAllString(post, ""))
}

// addTicketRecord keeps r's release record for its work package, which is closed after
// it unless keepOpen: its session continues. Callers hold mu.
func (s *Store) addTicketRecord(r *row, keepOpen bool) error {
	_, err := s.db.Exec(`INSERT INTO ticket_records (key, ticket, text, close) VALUES (?, ?, ?, ?)
		ON CONFLICT (key) DO UPDATE SET ticket = excluded.ticket, text = excluded.text, close = excluded.close, commented = 0`,
		r.Key(), r.delivery.Ticket, ticketText(s.finished(r)), !keepOpen)
	return err
}

// TicketRecords lists the release records still to go on their work packages, oldest
// key first.
func (s *Store) TicketRecords() ([]TicketRecord, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	rows, err := s.db.Query(`SELECT key, ticket, text, close, commented FROM ticket_records ORDER BY key`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var out []TicketRecord
	for rows.Next() {
		var t TicketRecord
		if err := rows.Scan(&t.Key, &t.Ticket, &t.Text, &t.Close, &t.Commented); err != nil {
			return nil, err
		}
		out = append(out, t)
	}
	return out, rows.Err()
}

// TicketCommented records that key's release record is on its work package, so it isn't
// commented twice.
func (s *Store) TicketCommented(key string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, err := s.db.Exec(`UPDATE ticket_records SET commented = 1 WHERE key = ?`, key)
	return err
}

// TicketRecorded ends key's record: commented, and closed or left open as it said.
func (s *Store) TicketRecorded(key string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, err := s.db.Exec(`DELETE FROM ticket_records WHERE key = ?`, key)
	return err
}

// InFlight lists every PR handed over, whoever owns it, that hasn't finished: not landed
// yet, or landed and still on its way to delivered.
func (s *Store) InFlight() []records.Note {
	s.mu.Lock()
	defer s.mu.Unlock()
	var out []records.Note
	for _, r := range s.prs {
		if r.inFlight() {
			out = append(out, r.Note)
		}
	}
	return out
}
