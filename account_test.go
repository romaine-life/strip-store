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

// The side panel reads the newest reading whole, and nothing before one is held (ATC-252).
func TestTheAccountReadingIsReadWhole(t *testing.T) {
	s, err := Open(filepath.Join(t.TempDir(), "state.db"))
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	server := NewServer(s)
	got, err := server.Dispatch("account-reading", []byte(`"claude"`))
	if err != nil || got != nil {
		t.Fatalf("before a reading: %v, %v", got, err)
	}
	if _, err := s.SetAccount(records.AccountReading{Provider: "claude", Observed: 7, Reading: []byte(`{"five_hour":null}`)}); err != nil {
		t.Fatal(err)
	}
	got, err = server.Dispatch("account-reading", []byte(`"claude"`))
	r, _ := got.(*records.AccountReading)
	if err != nil || r == nil || r.Observed != 7 || string(r.Reading) != `{"five_hour":null}` {
		t.Fatalf("after a reading: %+v, %v", got, err)
	}
}
