package stripstore

import (
	"testing"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// A commit handed over is followed by its key across a restart, as a PR is.
func TestACommitHandedOverIsStillDeliveringAfterARestart(t *testing.T) {
	s, path := open(t)
	sha := "7520489aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	n := records.Note{Host: "h", Repo: "o/at", Title: "Update menu to v66", URL: "https://h/o/at/commit/" + sha, State: "merged",
		Head: sha, Merge: sha, Merged: 1000, Session: "s1", Pane: "%1"}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if err := s.Hand(records.Note{Host: "h", Repo: "o/at", Merge: sha, Session: "s1"}); err != nil {
		t.Fatal(err)
	}
	s.Close()
	again, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer again.Close()
	d := again.Delivering()
	if len(d) != 1 || d[0].Key() != "h/o/at@"+sha || again.Owner(n) != "s1" {
		t.Fatalf("%+v", d)
	}
}
