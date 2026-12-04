package stripstore

import (
	"path/filepath"
	"strings"
	"testing"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// AGT-59: a session waiting on another session's PR is held while it lands and is
// delivered, hears a stall once and its delivery once, each as a remote wait of its own,
// while the owner hears what it always heard and a session that didn't opt in hears
// nothing.
func TestARemoteWaitHearsItsOwnNoticeAndTheOwnerHearsItsOwn(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	server := NewServer(s)
	n := handed(t, s)
	if err := s.Wait(n, "two"); err != nil {
		t.Fatal(err)
	}
	if got := s.Waiting("two"); got != "remote wait on r #1" {
		t.Fatalf("the waiter is held on %q", got)
	}
	if got := s.Waiting("one"); got != "landing r #1" {
		t.Fatalf("the owner's hold moved: %q", got)
	}
	if got := server.WaitingOn("two", time.Now()); !strings.HasPrefix(got, "**Remote wait · Checks running** · [t](u)\n") {
		t.Fatalf("the waiter's held block: %q", got)
	}
	if c := s.Conversation("c", "two"); len(c.PRs) != 1 || c.PRs[0].Key() != n.Key() {
		t.Fatalf("the waiter's strip doesn't show the PR: %+v", c.PRs)
	}
	for _, session := range []string{"two", "three"} {
		if got := take(t, s, session); got != "" {
			t.Fatalf("%s heard %q of a PR still landing", session, got)
		}
	}
	if got := s.Waiting("three"); got != "" {
		t.Fatalf("a session that didn't opt in is held on %q", got)
	}

	problem := records.NewNotice("Merge stopped", n.Title, n.URL).Text("commit", "abc").String()
	if _, err := s.Trouble(n, problem, "abc"); err != nil {
		t.Fatal(err)
	}
	if got := take(t, s, "one"); got != problem {
		t.Fatalf("the owner heard %q", got)
	}
	stalled := take(t, s, "two")
	for _, want := range []string{"**Remote wait stalled: t**", "| PR | [t](u) |", "| owner | session `one` |", "| stalled on | Merge stopped |", "| waiting for | its owner's fix |"} {
		if !strings.Contains(stalled, want) {
			t.Fatalf("the stall %q lacks %q", stalled, want)
		}
	}
	// The owner's session id is the waiting session's to read, not Nelson's (SO-12).
	if post, _, _ := strings.Cut(stalled, records.ForClaude); strings.Contains(post, "one") {
		t.Fatalf("the owner's id in the post: %q", stalled)
	}
	if got := take(t, s, "two"); got != "" {
		t.Fatalf("the stall was told twice: %q", got)
	}
	if got := s.Waiting("two"); got != "" {
		t.Fatalf("a stalled remote wait holds on %q", got)
	}
	if _, err := s.Moot(n, "def"); err != nil {
		t.Fatal(err)
	}
	if got := s.Waiting("two"); got != "remote wait on r #1" {
		t.Fatalf("the fix didn't hold the waiter again: %q", got)
	}

	merged := n
	merged.State, merged.Session, merged.Pane = "merged", "", ""
	if _, err := s.Note(merged); err != nil {
		t.Fatal(err)
	}
	if got := s.Waiting("two"); got != "remote wait on r #1" {
		t.Fatalf("the waiter isn't held through the delivery: %q", got)
	}
	done := records.Delivery{Done: true, Targets: []records.Target{{Repo: n.Repo, Tag: "v1.0.1", ReleaseURL: "https://h/o/r/releases/tag/v1.0.1", Released: true, Followed: true, Done: true}}}
	if _, err := s.Deliver(merged, done, ""); err != nil {
		t.Fatal(err)
	}
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("a clean landing woke the owner: %q", got)
	}
	over := take(t, s, "two")
	if !strings.HasPrefix(over, "**Remote wait over: t is live**\n") || strings.Contains(over, "Release complete") {
		t.Fatalf("the waiter heard %q", over)
	}
	for _, want := range []string{"| PR | [t](u) |", "| owner | session `one` |", "| release | r [v1.0.1](https://h/o/r/releases/tag/v1.0.1) |"} {
		if !strings.Contains(over, want) {
			t.Fatalf("%q lacks %q", over, want)
		}
	}
	for _, session := range []string{"one", "two", "three"} {
		if got := take(t, s, session); got != "" {
			t.Fatalf("%s heard %q after the delivery was told", session, got)
		}
		if got := s.Waiting(session); got != "" {
			t.Fatalf("%s is still held on %q", session, got)
		}
	}
}

// A PR already delivered answers a remote wait at once, and the owner hears nothing again.
func TestARemoteWaitOnADeliveredPRIsToldAtOnce(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	n := handed(t, s)
	n.State, n.Session, n.Pane = "merged", "", ""
	s.Note(n)
	s.Deliver(n, records.Delivery{Done: true, Targets: []records.Target{{Repo: n.Repo, Tag: "v2.0.0", Released: true, Followed: true, Done: true}}}, "")
	take(t, s, "one")
	if err := s.Wait(n, "two"); err != nil {
		t.Fatal(err)
	}
	if !s.RemoteOver(n, "two") {
		t.Fatal("a delivered PR's remote wait isn't over")
	}
	if got := s.Waiting("two"); got != "" {
		t.Fatalf("held on a delivered PR: %q", got)
	}
	if got := take(t, s, "two"); !strings.HasPrefix(got, "**Remote wait over: t is live**") || !strings.Contains(got, "| release | r v2.0.0 |") {
		t.Fatalf("%q", got)
	}
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("the owner heard its delivery again: %q", got)
	}
}

// An open PR nobody handed over is waited on through its merge, which is followed from
// then on with no owner, across a restart; the PR's owner can't wait on it, and closed it
// ends the wait.
func TestARemoteWaitOnAnOpenPRIsFollowedOnceMerged(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	n := records.Note{Host: "h", Repo: "o/r", Number: 3, Title: "t", URL: "u3", State: "awaiting", Session: "one", Pane: "%1"}
	s.Note(n)
	if err := s.Wait(n, ""); err == nil {
		t.Fatal("a wait with no session was taken")
	}
	if err := s.Wait(records.Note{Host: "h", Repo: "o/r", Number: 4}, "two"); err == nil {
		t.Fatal("a wait on a PR not recorded was taken")
	}
	if err := s.Wait(n, "two"); err != nil {
		t.Fatal(err)
	}
	if following, err := s.FollowWaited(n); following || err != nil || s.Landing(n) {
		t.Fatalf("an open PR was handed over: %v %v", following, err)
	}
	s.Close()
	s = landingStore(t, path)
	if got := s.Waiting("two"); got != "remote wait on r #3" {
		t.Fatalf("the wait didn't survive a restart: %q", got)
	}
	merged := n
	merged.State, merged.Session, merged.Pane = "merged", "", ""
	s.Note(merged)
	if following, err := s.FollowWaited(merged); !following || err != nil {
		t.Fatalf("a merged PR waited on isn't followed: %v %v", following, err)
	}
	if owner := s.Owner(merged); owner != "" {
		t.Fatalf("following it gave it to %q", owner)
	}
	if got := s.Waiting("two"); got != "remote wait on r #3" {
		t.Fatalf("%q", got)
	}

	closed := records.Note{Host: "h", Repo: "o/r", Number: 5, Title: "c", URL: "u5", State: "awaiting", Session: "one", Pane: "%1"}
	s.Note(closed)
	if err := s.Own(closed, "one"); err != nil {
		t.Fatal(err)
	}
	if err := s.Wait(closed, "one"); err == nil {
		t.Fatal("the owner waited on its own PR")
	}
	s.Wait(closed, "two")
	closed.State, closed.Session, closed.Pane = "closed", "", ""
	s.Note(closed)
	if got := take(t, s, "two"); !strings.HasPrefix(got, "**Remote wait over: c closed without landing**") {
		t.Fatalf("%q", got)
	}
}
