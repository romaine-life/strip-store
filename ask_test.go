package stripstore

import (
	"path/filepath"
	"testing"
)

func TestAsksAreHeardTogetherAndOnlyOnceTheWindowTookThem(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	s.Ask("one", "first")
	s.Ask("one", "second")
	tell, ok, err := s.Next("one")
	if !ok || err != nil || tell.Text != "first\n\nsecond" || !tell.Asks() {
		t.Fatal(tell, ok, err)
	}
	// The window didn't take it: it is still there to tell.
	if again, _, _ := s.Next("one"); again.Text != tell.Text {
		t.Fatal(again)
	}
	// One sent while the first two went out is kept for the next wake.
	s.Ask("one", "third")
	if told, err := s.Told(tell); !told || err != nil {
		t.Fatal(told, err)
	}
	if p := take(t, s, "one"); p != "third" {
		t.Fatal(p)
	}
	if p := take(t, s, "one"); p != "" {
		t.Fatal("told twice:", p)
	}
}

func TestAnAskSurvivesTheOwnerRestarting(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	s.Ask("one", "kept")
	s.Close()
	s = landingStore(t, path)
	if p := take(t, s, "one"); p != "kept" {
		t.Fatal(p)
	}
}
