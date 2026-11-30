package stripstore

import (
	"path/filepath"
	"testing"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// The newest reading of the account's limits is kept, an older one arriving late is not,
// and the reading outlives strip-owner (ATC-96).
func TestAccountKeepsTheNewestReading(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	if _, ok := s.Account("claude"); ok {
		t.Fatal("a new store has a reading")
	}
	for _, c := range []struct {
		observed int64
		reading  string
		kept     bool
	}{{10, `{"a":1}`, true}, {5, `{"a":0}`, false}, {10, `{"a":2}`, false}, {11, `{"a":3}`, true}} {
		kept, err := s.SetAccount(records.AccountReading{Provider: "claude", Observed: c.observed, Reading: []byte(c.reading)})
		if err != nil || kept != c.kept {
			t.Fatalf("%d: kept %v, %v", c.observed, kept, err)
		}
	}
	s.Close()
	s, err = Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	r, ok := s.Account("claude")
	if !ok || r.Observed != 11 || string(r.Reading) != `{"a":3}` {
		t.Fatalf("after reopening: %+v %v", r, ok)
	}
}
