package stripstore

import (
	"database/sql"
	"fmt"
	"path/filepath"
	"testing"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

func openTimed(t *testing.T) *Store {
	t.Helper()
	s, err := Open(filepath.Join(t.TempDir(), "state.db"))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { s.Close() })
	return s
}

func build(state string, took int64) records.Check {
	return records.Check{Name: "CI / build", State: state, Took: took}
}

func TestChecksSurviveARestartAndAToolThatDidNotReadThem(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	n := records.Note{Repo: "o/r", Number: 1, URL: "u", State: "CI running", Updated: 5, Session: "s", Head: "abc", Opened: 3, Checks: []records.Check{{Name: "CI / build", State: records.CheckRunning, Started: 4}}}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Note(records.Note{Repo: "o/r", Number: 1, URL: "u", State: "conflict", Updated: 6, Session: "s"}); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s, err = Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	got := s.Conversation("c", "s").PRs[0]
	if got.Head != "abc" || got.Opened != 3 || len(got.Checks) != 1 || got.Checks[0].Started != 4 {
		t.Fatalf("lost the read: %+v", got)
	}
}

func TestACheckMovingIsAChange(t *testing.T) {
	s := openTimed(t)
	n := records.Note{Repo: "o/r", Number: 1, URL: "u", State: "CI running", Updated: 5, Head: "abc", Checks: []records.Check{build(records.CheckRunning, 0)}}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	n.Checks = []records.Check{build(records.CheckPassed, 9)}
	if changed, err := s.Note(n); err != nil || !changed {
		t.Fatalf("changed=%v err=%v", changed, err)
	}
}

func TestUsualIsTheMedianOfWhatRan(t *testing.T) {
	s := openTimed(t)
	for i, took := range []int64{10, 500, 30} {
		n := records.Note{Repo: "o/r", Number: i + 1, URL: fmt.Sprintf("u%d", i), State: "merged", Updated: 50, Session: "s", Head: fmt.Sprintf("h%d", i),
			Opened: 100, Merged: 100 + took, Checks: []records.Check{build(records.CheckPassed, took), {Name: "CI / pcs", State: records.CheckSkipped}}}
		for range 2 { // read twice, counted once
			if _, err := s.Note(n); err != nil {
				t.Fatal(err)
			}
		}
	}
	// None of these say how long anything takes.
	for i, n := range []records.Note{
		{Head: "failed", Checks: []records.Check{build(records.CheckFailed, 9000)}},
		{Head: "unfinished", Opened: 1, Merged: 9000, State: "merged", Checks: []records.Check{build(records.CheckRunning, 0)}},
		{Head: "no checks", Opened: 1, Merged: 9000, State: "merged"},
	} {
		n.Repo, n.Number, n.URL, n.Updated, n.Session = "o/r", 10+i, fmt.Sprintf("x%d", i), 60, "s"
		if _, err := s.Note(n); err != nil {
			t.Fatal(err)
		}
	}
	for _, p := range s.Conversation("c", "s").PRs {
		if p.Usual != 30 {
			t.Fatalf("whole PR usually %d", p.Usual)
		}
		for _, check := range p.Checks {
			want := int64(30)
			if check.Name == "CI / pcs" {
				want = 0
			}
			if check.Usual != want {
				t.Fatalf("%s usually %d", check.Name, check.Usual)
			}
		}
	}
}

func TestUsualKeepsToRecentRuns(t *testing.T) {
	s := openTimed(t)
	var times []records.Timing
	for i := range timingsKept {
		times = append(times, records.Timing{Repo: "o/r", Name: records.WholePR, Source: fmt.Sprintf("new%d", i), Seconds: 7, At: int64(1000 + i)})
	}
	times = append(times, records.Timing{Repo: "o/r", Name: records.WholePR, Source: "old", Seconds: 900, At: 1})
	if err := s.AddTimings(times); err != nil {
		t.Fatal(err)
	}
	if !s.Timed("o/r") || s.Timed("o/other") {
		t.Fatal("Timed")
	}
	if got := s.usual("o/r", records.WholePR); got != 7 {
		t.Fatalf("usual %d", got)
	}
}

func TestADatabaseFromBeforeChecksOpens(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	db, err := sql.Open("sqlite", "file:"+path)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := db.Exec(schema + `INSERT INTO prs (key, host, repo, number, title, url, state, detail, updated, stale) VALUES ('/o/r#1', '', 'o/r', 1, 'T', 'u', 'merged', '', 1, 0);
		INSERT INTO links (key, session, pane) VALUES ('/o/r#1', 's', '%1');`); err != nil {
		t.Fatal(err)
	}
	db.Close()
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	if got := s.Conversation("c", "s").PRs; len(got) != 1 || got[0].Head != "" || got[0].State != "merged" {
		t.Fatalf("%+v", got)
	}
}

func TestAReleaseIsFollowedUntilItsRunEnds(t *testing.T) {
	s := openTimed(t)
	n := records.Note{Repo: "o/r", Number: 7, URL: "u7", State: "merged", Updated: 50, Session: "s", Head: "h7", Merge: "m7",
		Opened: 100, CIStarted: 110, CIFinished: 400, Merged: 500, Release: records.CheckRunning, ReleaseStarted: 510,
		Checks: []records.Check{build(records.CheckPassed, 290)}}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if got := s.Unfinished(); len(got) != 1 || got[0].Merge != "m7" {
		t.Fatalf("a releasing PR isn't followed: %+v", got)
	}
	n.Release, n.Released = records.CheckPassed, 690
	if changed, err := s.Note(n); err != nil || !changed {
		t.Fatalf("changed=%v err=%v", changed, err)
	}
	if got := s.Unfinished(); len(got) != 0 {
		t.Fatalf("a released PR is still followed: %+v", got)
	}
	got := s.Conversation("c", "s").PRs[0]
	if got.UsualCI != 290 || got.UsualRelease != 180 || got.UsualTotal != 580 || got.Released != 690 {
		t.Fatalf("stage times: %+v", got)
	}
	// A tool that didn't read the PR leaves its stages alone.
	if _, err := s.Note(records.Note{Repo: "o/r", Number: 7, URL: "u7", State: "merged", Updated: 60, Session: "s"}); err != nil {
		t.Fatal(err)
	}
	if got := s.Conversation("c", "s").PRs[0]; got.Release != records.CheckPassed || got.CIStarted != 110 {
		t.Fatalf("lost the stages: %+v", got)
	}
}
