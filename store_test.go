package stripstore

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

func open(t *testing.T) (*Store, string) {
	t.Helper()
	path := filepath.Join(t.TempDir(), "state.db")
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { s.Close() })
	return s, path
}

func pr(session, state string, updated int64) records.Note {
	return records.Note{Host: "forge", Repo: "o/r", Number: 1, Title: "T", URL: "https://x/1", State: state, Detail: "d", Updated: updated, Pane: "%1", Session: session}
}

func TestEverythingSurvivesARestart(t *testing.T) {
	s, path := open(t)
	if _, err := s.Note(pr("one", "awaiting", 10)); err != nil {
		t.Fatal(err)
	}
	if saved, err := s.Save("claude-one", 0, []byte(`{"focus":{"team":"x"}}`)); err != nil || !saved {
		t.Fatal(saved, err)
	}
	if err := s.SetStale(pr("", "", 0), true); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	c := s.Conversation("claude-one", "one")
	if c.Version != 1 || string(c.State) != `{"focus":{"team":"x"}}` {
		t.Fatalf("state: %+v", c)
	}
	if len(c.PRs) != 1 || c.PRs[0].State != "awaiting" || c.PRs[0].Session != "one" || c.PRs[0].Pane != "%1" || len(c.History) != 1 {
		t.Fatalf("PRs: %+v", c)
	}
	if open := s.Unfinished(); len(open) != 1 || !open[0].Stale || open[0].Sessions[0] != "one" {
		t.Fatalf("open: %+v", open)
	}
}

func TestASecondSessionTakesThePRFromNobody(t *testing.T) {
	s, _ := open(t)
	s.Note(pr("one", "awaiting", 10))
	s.Note(pr("two", "awaiting", 20))
	if c := s.Conversation("claude-one", "one"); len(c.PRs) != 1 {
		t.Fatalf("first session lost it: %+v", c)
	}
	if c := s.Conversation("claude-two", "two"); len(c.PRs) != 1 || len(c.History) != 1 {
		t.Fatalf("second session: %+v", c)
	}
}

func TestAReadWithNoSessionLinksNobodyAndKeepsADismissalDismissed(t *testing.T) {
	s, _ := open(t)
	s.Note(pr("one", "awaiting", 10))
	changed, err := s.Note(pr("", "awaiting", 20))
	if err != nil || changed {
		t.Fatal(changed, err)
	}
	c := s.Conversation("claude-one", "one")
	if c.PRs[0].Updated != 10 {
		t.Fatalf("a read with no news moved Updated: %+v", c.PRs[0])
	}
	if open := s.Unfinished(); len(open[0].Sessions) != 1 {
		t.Fatalf("%+v", open)
	}
	if changed, _ := s.Note(pr("", "merged", 30)); !changed {
		t.Fatal("a real change reported none")
	}
	c = s.Conversation("claude-one", "one")
	if c.PRs[0].State != "merged" || c.PRs[0].Updated != 10 || len(c.History) != 2 || c.History[1].Updated != 30 {
		t.Fatalf("every holder hears the change: %+v", c)
	}
	if len(s.Unfinished()) != 0 {
		t.Fatal("a merged PR is still listed as open")
	}
}

func TestHistoryIsBounded(t *testing.T) {
	s, path := open(t)
	for i := range historyKept + 5 {
		n := pr("one", "awaiting", int64(i))
		n.Detail = strings.Repeat("x", i%7) + string(rune('a'+i%26))
		if _, err := s.Note(n); err != nil {
			t.Fatal(err)
		}
	}
	if got := len(s.Conversation("c", "one").History); got != historyKept {
		t.Fatal(got)
	}
	s.Close()
	again, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer again.Close()
	if got := len(again.Conversation("c", "one").History); got != historyKept {
		t.Fatal(got)
	}
}

func TestSaveRefusesAStaleVersion(t *testing.T) {
	s, _ := open(t)
	if saved, _ := s.Save("c", 0, []byte(`1`)); !saved {
		t.Fatal("first save refused")
	}
	if saved, _ := s.Save("c", 0, []byte(`2`)); saved {
		t.Fatal("a save from a stale read went through")
	}
}

func writeJSON(t *testing.T, path string, v any) {
	t.Helper()
	data, err := json.Marshal(v)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, data, 0600); err != nil {
		t.Fatal(err)
	}
}

func TestImportTakesLinksNotStateAndRemovesTheFolders(t *testing.T) {
	base := t.TempDir()
	prs := filepath.Join(base, "pr-strip")
	done := records.Note{Repo: "o/done", Number: 1, URL: "https://x/done", State: "merged", Updated: 5, Session: "one"}
	waiting := records.Note{Repo: "o/old", Number: 2, URL: "https://x/old", State: "awaiting", Updated: 6, Session: "one"}
	nobody := records.Note{Repo: "o/none", Number: 3, URL: "https://x/none", State: "awaiting", Updated: 7}
	writeJSON(t, filepath.Join(prs, "o__done__1.json"), done)
	writeJSON(t, filepath.Join(prs, "o__old__2.json"), waiting)
	writeJSON(t, filepath.Join(prs, "o__none__3.json"), nobody)
	writeJSON(t, filepath.Join(prs, "history", "one.jsonl"), done)
	writeJSON(t, filepath.Join(base, "tmux-strip", "claude-one.json"), map[string]any{
		"focus": map[string]string{"team": "kept"}, "cleared": map[string]int64{"o__done__1.json": 9, "https://x/other": 3}})
	os.WriteFile(filepath.Join(base, "tmux-strip", "claude-one.json.lock"), nil, 0600)

	s, _ := open(t)
	if err := s.Import(base); err != nil {
		t.Fatal(err)
	}
	c := s.Conversation("claude-one", "one")
	if len(c.PRs) != 2 || len(c.History) != 1 || c.Version != 1 {
		t.Fatalf("%+v", c)
	}
	var state struct {
		Focus   struct{ Team string }
		Cleared map[string]int64
	}
	if err := json.Unmarshal(c.State, &state); err != nil {
		t.Fatal(err)
	}
	if state.Focus.Team != "kept" || state.Cleared["https://x/done"] != 9 || state.Cleared["https://x/other"] != 3 || len(state.Cleared) != 2 {
		t.Fatalf("%+v", state)
	}
	open := s.Unfinished()
	if len(open) != 1 || open[0].Repo != "o/old" || !open[0].Stale {
		t.Fatalf("an unfinished record must come over stale, one with no session not at all: %+v", open)
	}
	for _, dir := range []string{prs, filepath.Join(base, "tmux-strip")} {
		if _, err := os.Stat(dir); !os.IsNotExist(err) {
			t.Fatalf("%s is still there: %v", dir, err)
		}
	}
	if err := s.Import(base); err != nil {
		t.Fatal("a second start with nothing to import:", err)
	}
}

func TestImportNeverOverwritesWhatTheStoreHolds(t *testing.T) {
	base := t.TempDir()
	writeJSON(t, filepath.Join(base, "pr-strip", "o__r__1.json"), records.Note{Host: "forge", Repo: "o/r", Number: 1, URL: "https://x/1", State: "awaiting", Session: "late"})
	writeJSON(t, filepath.Join(base, "tmux-strip", "claude-one.json"), map[string]string{"old": "yes"})
	s, _ := open(t)
	s.Note(pr("one", "merged", 10))
	s.Save("claude-one", 0, []byte(`{"new":1}`))
	if err := s.Import(base); err != nil {
		t.Fatal(err)
	}
	c := s.Conversation("claude-one", "one")
	if c.PRs[0].State != "merged" || string(c.State) != `{"new":1}` {
		t.Fatalf("%+v", c)
	}
}

func TestWaitWakesOnNewsAndNotOnAnotherRepo(t *testing.T) {
	s, _ := open(t)
	server := NewServer(s)
	mark := server.mark("o/r")
	done := make(chan uint64, 1)
	go func() { done <- server.wait(records.WaitRequest{Repo: "o/r", Seq: mark, Seconds: 30}) }()
	server.Bump("o/other")
	select {
	case <-done:
		t.Fatal("woke for another repo")
	case <-time.After(50 * time.Millisecond):
	}
	server.Bump("o/r")
	select {
	case got := <-done:
		if got == mark {
			t.Fatal(got)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("never woke")
	}
	before := server.mark("o/r")
	server.Bump("")
	if got := server.wait(records.WaitRequest{Repo: "o/r", Seq: before, Seconds: 30}); got == before {
		t.Fatal("a reconnect must wake every wait")
	}
	if got := server.wait(records.WaitRequest{Repo: "o/r", Seq: server.mark("o/r"), Seconds: 0}); got != server.mark("o/r") {
		t.Fatal(got)
	}
}

func TestCallReachesTheOwnerOverItsSocket(t *testing.T) {
	short, err := os.MkdirTemp("", "so") // a socket's path has a short limit
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(short) })
	t.Setenv("XDG_STATE_HOME", short)
	if err := os.MkdirAll(records.Dir(), 0700); err != nil {
		t.Fatal(err)
	}
	s, _ := open(t)
	server := NewServer(s)
	l, err := listen()
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	go server.Serve(l)
	if err := records.Call("note", pr("one", "awaiting", 10), nil); err != nil {
		t.Fatal(err)
	}
	var c records.Conversation
	if err := records.Call("conversation", records.ConversationRef{ID: "claude-one", Session: "one"}, &c); err != nil {
		t.Fatal(err)
	}
	if len(c.PRs) != 1 || c.PRs[0].Title != "T" {
		t.Fatalf("%+v", c)
	}
	if err := records.Call("nonsense", nil, nil); err == nil || !strings.Contains(err.Error(), "nonsense") {
		t.Fatal(err)
	}
}

// merge-queue's place and the PR it links come from a read of the whole PR: they survive a
// restart, a note without a read keeps them, and any conversation's side panel finds the
// PR by its URL, held or not.
func TestThePlaceInLineIsKeptAndThePRFoundByURL(t *testing.T) {
	s, path := open(t)
	n := pr("", "awaiting", 10)
	n.Head, n.Queue, n.Ahead = "abc", "2nd in line, behind #7: X", "https://x/7"
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	if _, err := s.Note(pr("", "awaiting", 20)); err != nil {
		t.Fatal(err)
	}
	got, ok := s.PR("https://x/1")
	if !ok || got.Queue != n.Queue || got.Ahead != n.Ahead {
		t.Fatalf("found %v: %+v", ok, got)
	}
	if _, ok := s.PR("https://x/2"); ok {
		t.Fatal("found a PR the records don't hold")
	}
}
