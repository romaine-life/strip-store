package stripstore

import (
	"path/filepath"
	"strings"
	"testing"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// AGT-48: a PR handed over is waited on by where it stands: its CI, merge-queue's merge,
// the run on its merge commit, then the rest of its delivery.
func TestAPRHandedOverIsWaitedOnByItsPhase(t *testing.T) {
	for _, c := range []struct {
		note records.Note
		want string
	}{
		{records.Note{State: "CI running"}, records.PhaseCI},
		{records.Note{State: "APPROVED", Checks: []records.Check{{Name: "test", State: records.CheckRunning}}}, records.PhaseCI},
		{records.Note{State: "awaiting", Checks: []records.Check{{Name: "test", State: records.CheckWaiting}}}, records.PhaseCI},
		{records.Note{State: "awaiting", Checks: []records.Check{{Name: "test", State: records.CheckPassed}}}, records.PhaseMerge},
		{records.Note{State: "APPROVED", Queue: "2nd in line, behind #41: its title"}, records.PhaseMerge},
		{records.Note{State: "merged", Release: records.CheckRunning}, records.PhaseMainCI},
		{records.Note{State: "merged", Release: records.CheckWaiting}, records.PhaseMainCI},
		{records.Note{State: "merged", Release: records.CheckPassed}, records.PhaseDelivery},
		{records.Note{State: "merged"}, records.PhaseDelivery},
	} {
		if got := c.note.Phase(); got != c.want {
			t.Errorf("%+v: %q, want %q", c.note, got, c.want)
		}
	}
}

// handOverFrom hands a PR over from session, which owns it.
func handOverFrom(t *testing.T, s *Store, session string, number int, state string) records.Note {
	t.Helper()
	n := records.Note{Host: "h", Repo: "o/r", Number: number, Title: "t", URL: "u", State: state, Session: session, Pane: "%1"}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if err := s.Hand(n); err != nil {
		t.Fatal(err)
	}
	return n
}

// ATC-183: what at-claude's held block shows is one PR as its post, one tool's hold as a
// sentence, and more than one thing as a table of each; a PR with something to fix is
// none, and @claude-hold stays as it was.
func TestWaitingOnShowsOneThingOrATableOfEach(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	server := NewServer(s)
	now := time.Now()
	if got := server.WaitingOn("one", now); got != "" {
		t.Fatalf("waiting on %q with nothing held", got)
	}
	first := handOverFrom(t, s, "one", 1, "CI running")
	if got := server.WaitingOn("one", now); !strings.HasPrefix(got, "**Checks running** · [t](u)\n") {
		t.Fatalf("waiting on %q", got)
	}
	release := server.Hold(records.HoldRequest{Session: "one", Label: "wp wait AGT-1"})
	got := server.WaitingOn("one", now)
	for _, want := range []string{"**Waiting on 2 things**", "| [t](u) | checks running |", "| Waiting for AGT-1 to close | |"} {
		if !strings.Contains(got, want) {
			t.Fatalf("a PR and a tool's hold: %q lacks %q", got, want)
		}
	}
	if got := server.Waiting("one"); got != "wp wait AGT-1" {
		t.Fatalf("@claude-hold moved: %q", got)
	}
	release()
	second := handOverFrom(t, s, "one", 2, "awaiting")
	if got := server.WaitingOn("one", now); !strings.HasPrefix(got, "**Waiting on 2 things**") {
		t.Fatalf("two PRs: %q", got)
	}
	if _, err := s.Trouble(first, "CI failed: test", "aaaaaaa1"); err != nil {
		t.Fatal(err)
	}
	if got := server.WaitingOn("one", now); !strings.HasPrefix(got, "**Waiting to merge** · ") {
		t.Fatalf("a PR with a problem was still waited on: %q", got)
	}
	if got := server.Waiting("one"); got != "landing r #2" {
		t.Fatalf("@claude-hold moved: %q", got)
	}
	merged := second
	// A read of the whole PR, as one carrying its head is: it sets the release stage.
	merged.State, merged.Head, merged.Release, merged.Session, merged.Pane = "merged", "bbbbbbb2", records.CheckRunning, "", ""
	if _, err := s.Note(merged); err != nil {
		t.Fatal(err)
	}
	if got := server.WaitingOn("one", now); !strings.HasPrefix(got, "**Release running** · ") {
		t.Fatalf("merged and releasing: %q", got)
	}
	if got := server.WaitingOn("other", now); got != "" {
		t.Fatalf("another session waits on %q", got)
	}
}

// ATC-183: a hold on a PR the records hold (pr land's, or a tool's such as pull-request ready's) is
// that PR, not a second thing; one on a PR they don't is a sentence naming no tool.
func TestAHoldOnAHeldPRIsThatPR(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	server := NewServer(s)
	now := time.Now()
	handOverFrom(t, s, "one", 1, "awaiting")
	for _, label := range []string{"landing r #1", "pull-request ready o/r#1"} {
		release := server.Hold(records.HoldRequest{Session: "one", Label: label})
		if got := server.WaitingOn("one", now); !strings.HasPrefix(got, "**Waiting to merge** · ") {
			t.Fatalf("%s counted apart from its PR: %q", label, got)
		}
		release()
	}
	release := server.Hold(records.HoldRequest{Session: "two", Label: "delivering other #7"})
	defer release()
	if got := server.WaitingOn("two", now); got != "Waiting for other #7 to be delivered" {
		t.Fatalf("a land hold on a PR the records don't hold: %q", got)
	}
	other := server.Hold(records.HoldRequest{Session: "two", Label: "pull-request watch o/other#8"})
	defer other()
	if got := server.WaitingOn("two", now); !strings.HasPrefix(got, "**Waiting on 2 things**") {
		t.Fatalf("two holds: %q", got)
	}
}

// ATC-183: no tool's name reaches the held block.
func TestAToolsHoldIsSaidWithoutItsName(t *testing.T) {
	for label, want := range map[string]string{
		"wp wait AGT-1":                   "Waiting for AGT-1 to close",
		"wp wait AGT-1 AGT-2 X-3":         "Waiting for AGT-1, AGT-2 and X-3 to close",
		"pull-request logs":               "Following a CI job's log",
		"pull-request apply-watch o/r#4":  "Waiting for r #4's apply",
		"pull-request manual-apply o/r#4": "Waiting for r #4's manual apply",
		"pull-request merge-watch o/r#4":  "Waiting for r #4 to merge",
		"pull-request watch o/r#4":        "Waiting for r #4's checks",
		"pull-request ready o/r#4":        "Waiting for r #4 to be ready",
		"landing r #4":                    "Waiting for r #4 to land",
	} {
		if got := holdSentence(label); got != want {
			t.Errorf("%s: %q, want %q", label, got, want)
		}
	}
}
