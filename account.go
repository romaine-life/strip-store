package stripstore

import (
	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// An account reading is what Claude says of the subscription's usage limits, its
// get_usage answer's rate_limits, kept whole: the strip reads the windows it draws from
// it (ATC-96). It is the account's, not a conversation's, so every strip shows the newest.

const accountSchema = `
CREATE TABLE IF NOT EXISTS account (
	provider TEXT PRIMARY KEY, observed INTEGER NOT NULL, reading BLOB NOT NULL);`

// SetAccount keeps r unless a reading as new is held, and says whether it kept it.
func (s *Store) SetAccount(r records.AccountReading) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if held, ok := s.accounts[r.Provider]; ok && held.Observed >= r.Observed {
		return false, nil
	}
	if _, err := s.db.Exec(`INSERT INTO account (provider, observed, reading) VALUES (?, ?, ?)
		ON CONFLICT (provider) DO UPDATE SET observed = excluded.observed, reading = excluded.reading`,
		r.Provider, r.Observed, []byte(r.Reading)); err != nil {
		return false, err
	}
	s.accounts[r.Provider] = r
	return true, nil
}

// Account is the newest reading of provider's limits.
func (s *Store) Account(provider string) (records.AccountReading, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r, ok := s.accounts[provider]
	return r, ok
}

func (s *Store) loadAccounts() error {
	rows, err := s.db.Query(`SELECT provider, observed, reading FROM account`)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		var r records.AccountReading
		var reading []byte
		if err := rows.Scan(&r.Provider, &r.Observed, &reading); err != nil {
			return err
		}
		r.Reading = reading
		s.accounts[r.Provider] = r
	}
	return rows.Err()
}
