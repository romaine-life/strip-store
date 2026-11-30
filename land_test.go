package stripstore

import (
	"encoding/json"
	"path/filepath"
	"strings"
	"testing"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

func landingStore(t *testing.T, path string) *Store {
	t.Helper()
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { s.Close() })
	return s
}

// take is a session's window taking what it hasn't heard, "" for nothing.
func take(t *testing.T, s *Store, session string) string {
	t.Helper()
	tell, ok, err := s.Next(session)
	if err != nil {
		t.Fatal(err)
	}
	if !ok {
		return ""
	}
	if told, err := s.Told(tell); !told || err != nil {
		t.Fatal(told, err)
	}
	return tell.Text
}

func handed(t *testing.T, s *Store) records.Note {
	t.Helper()
	n := records.Note{Host: "h", Repo: "o/r", Number: 1, Title: "t", URL: "u", State: "CI running", Session: "one", Pane: "%1"}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if err := s.Hand(n); err != nil {
		t.Fatal(err)
	}
	return n
}

func TestAProblemIsToldOnceAndANewOneIsTold(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	n := handed(t, s)
	if p := take(t, s, "one"); p != "" {
		t.Fatal(p)
	}
	if news, err := s.Trouble(n, "failed on abc", "abc"); !news || err != nil {
		t.Fatal(news, err)
	}
	if p := take(t, s, "one"); p != "failed on abc" {
		t.Fatal(p)
	}
	if p := take(t, s, "one"); p != "" {
		t.Fatal("told twice", p)
	}
	if news, _ := s.Trouble(n, "failed on abc", "abc"); news {
		t.Fatal("the same problem was news")
	}
	if news, _ := s.Trouble(n, "failed on def", "def"); !news {
		t.Fatal("a fix that failed was no news")
	}
	if p := take(t, s, "one"); p != "failed on def" {
		t.Fatal(p)
	}
}

// A clean landing wakes nobody (AGT-83): the session handed it off with its notes on the
// work package.
func TestAnotherSessionHearsNothingAndADeliveredPRWakesNobody(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	n := handed(t, s)
	s.Trouble(n, "failed", "abc")
	if p := take(t, s, "two"); p != "" {
		t.Fatal(p)
	}
	n.State, n.Session, n.Pane = "merged", "", ""
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if p := take(t, s, "one"); p != "" {
		t.Fatal("a merged PR on its way was told", p)
	}
	if s.Landing(n) {
		t.Fatal("a merged PR is still landing")
	}
	if c := s.Conversation("c", "one"); len(c.PRs) != 1 || c.PRs[0].Delivered {
		t.Fatalf("delivered while on its way: %+v", c.PRs)
	}
	done := records.Delivery{Done: true, Targets: []records.Target{{Repo: n.Repo, Tag: "v1.0.1", Released: true, Followed: true, Done: true}}}
	if news, err := s.Deliver(n, done, ""); !news || err != nil {
		t.Fatal(news, err)
	}
	if p := take(t, s, "one"); p != "" {
		t.Fatal("a clean landing woke the session", p)
	}
	if c := s.Conversation("c", "one"); len(c.PRs) != 1 || !c.PRs[0].Delivered {
		t.Fatalf("%+v", c.PRs)
	}
}

func TestLandingSurvivesARestartAndAReadOfThePR(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	n := handed(t, s)
	s.Trouble(n, "failed", "abc")
	take(t, s, "one")
	n.Detail, n.Session, n.Pane = "1 check(s) failed", "", ""
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if !s.Landing(n) {
		t.Fatal("a read dropped the mark")
	}
	s.Close()
	again := landingStore(t, path)
	if !again.Landing(n) {
		t.Fatal("a restart dropped the mark")
	}
	if p := take(t, again, "one"); p != "" {
		t.Fatal("a problem already told came back", p)
	}
}

// A problem keeps the head it was found on across a restart, and a database from before
// AHT-85 gains the column with its problems standing until a look replaces them.
func TestAProblemsHeadIsKeptAndAPushPastItMakesItMoot(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	n := handed(t, s)
	s.Trouble(n, "failed on abc", "abc")
	s.Close()
	s = landingStore(t, path)
	if p := s.Problems("one"); len(p) != 1 || p[0].Head != "abc" {
		t.Fatalf("problems %v", p)
	}
	if p := s.Problems("two"); len(p) != 0 {
		t.Fatalf("another session's problems %v", p)
	}
	if moot, err := s.Moot(n, "abc"); moot || err != nil {
		t.Fatal("moot on its own head", err)
	}
	if moot, err := s.Moot(n, "def"); !moot || err != nil {
		t.Fatal("not moot past its head", err)
	}
	if p := take(t, s, "one"); p != "" {
		t.Fatal("a moot problem was told", p)
	}
	if !s.Front(n) {
		t.Fatal("a PR whose problem is moot didn't take its place")
	}
}

func TestAnOlderDatabaseGainsTheProblemsHead(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	n := handed(t, s)
	if _, err := s.db.Exec(`ALTER TABLE landing DROP COLUMN problem_head`); err != nil {
		t.Fatal(err)
	}
	if _, err := s.db.Exec(`UPDATE landing SET problem = 'failed'`); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	if p := s.Problems("one"); len(p) != 0 {
		t.Fatalf("an old problem has a head: %v", p)
	}
	if moot, _ := s.Moot(n, "def"); moot {
		t.Fatal("an old problem with no head was made moot")
	}
	if s.Front(n) {
		t.Fatal("an old problem was lost")
	}
}

func TestAHandOverIsReadAtOnce(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	n := records.Note{Host: "h", Repo: "o/r", Number: 1, Title: "t", URL: "u", State: "merged"}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	server := NewServer(s)
	var read []string
	server.Handed = func(h records.Note) { read = append(read, h.Key()) }
	params, _ := json.Marshal(records.Note{Host: n.Host, Repo: n.Repo, Number: n.Number})
	if _, err := server.Dispatch("land", params); err != nil {
		t.Fatal(err)
	}
	if len(read) != 1 || read[0] != n.Key() || !s.IsDelivering(n) {
		t.Fatalf("a merged PR handed over is read and delivered: read %q, delivering %v", read, s.IsDelivering(n))
	}
}

// AGENT-241, AGT-37: hearing a PR's problem or delivery is its owner's alone, told once
// and kept across a restart. A session that reads the PR, or hands it over again, links it
// and hears nothing, even of a PR delivered before it looked.
func TestOnlyTheOwnerHearsAPRsProblemAndNobodyItsDelivery(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	n := handed(t, s)
	read := n
	read.Session, read.Pane = "two", "%2"
	if _, err := s.Note(read); err != nil {
		t.Fatal(err)
	}
	if err := s.Hand(read); err != nil {
		t.Fatal(err)
	}
	if owner := s.Owner(n); owner != "one" {
		t.Fatalf("owned by %q", owner)
	}
	s.Trouble(n, "failed", "abc")
	if p := take(t, s, "two"); p != "" {
		t.Fatalf("a reader heard the problem: %q", p)
	}
	if p := s.Problems("two"); len(p) != 0 {
		t.Fatalf("a reader's problems %v", p)
	}
	if p := take(t, s, "one"); p != "failed" {
		t.Fatalf("the owner didn't hear the problem: %q", p)
	}
	n.State, n.Session, n.Pane = "merged", "", ""
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if w := s.Waiting("two"); w != "" {
		t.Fatalf("a reader waits on %q", w)
	}
	done := records.Delivery{Done: true, Targets: []records.Target{{Repo: n.Repo, Tag: "v1.0.1", Released: true, Followed: true, Done: true}}}
	if _, err := s.Deliver(n, done, ""); err != nil {
		t.Fatal(err)
	}
	late := read
	late.Session, late.Pane, late.State = "three", "%3", "merged"
	if _, err := s.Note(late); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	if got := s.AlertFor(n); got != "one" {
		t.Fatalf("alerted %q, not the owner, after a restart", got)
	}
	for _, session := range []string{"one", "two", "three"} {
		if p := take(t, s, session); p != "" {
			t.Fatalf("%s heard %q", session, p)
		}
	}
}

// AGT-37: the owner gives a PR to another session, which hears what it hadn't, or frees
// it for the next session to hand it over; no other session can give it away.
func TestTheOwnerGivesAPRAwayOrFreesIt(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	n := handed(t, s)
	s.Trouble(n, "failed", "abc")
	if err := s.Give(n, "two", "three"); err == nil || !strings.Contains(err.Error(), "session one owns") {
		t.Fatalf("a session that doesn't own it gave it away: %v", err)
	}
	if err := s.Give(n, "one", "two"); err != nil {
		t.Fatal(err)
	}
	if p := take(t, s, "one"); p != "" {
		t.Fatalf("the old owner still hears it: %q", p)
	}
	if p := take(t, s, "two"); p != "failed" {
		t.Fatalf("the new owner didn't hear the problem: %q", p)
	}
	if c := s.Conversation("c", "two"); len(c.PRs) != 1 {
		t.Fatalf("the new owner's strip doesn't show it: %+v", c.PRs)
	}
	if err := s.Give(n, "two", ""); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	if owner := s.Owner(n); owner != "" {
		t.Fatalf("a freed PR is %q's", owner)
	}
	if err := s.Give(n, "two", "three"); err == nil || !strings.Contains(err.Error(), "nobody owns") {
		t.Fatalf("a freed PR was given away: %v", err)
	}
	next := n
	next.Session, next.Pane = "four", "%4"
	if _, err := s.Note(next); err != nil {
		t.Fatal(err)
	}
	if err := s.Hand(next); err != nil {
		t.Fatal(err)
	}
	if owner := s.Owner(n); owner != "four" {
		t.Fatalf("handing over a freed PR made it %q's", owner)
	}
}

// AGT-37: the session that opened a PR and left it open owns it, whoever hands it over.
func TestTheSessionThatOpenedAPROwnsIt(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	n := records.Note{Host: "h", Repo: "o/r", Number: 1, Title: "t", URL: "u", State: "awaiting", Session: "opener", Pane: "%1"}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if err := s.Own(n, "opener"); err != nil {
		t.Fatal(err)
	}
	other := n
	other.Session, other.Pane = "other", "%2"
	if _, err := s.Note(other); err != nil {
		t.Fatal(err)
	}
	if err := s.Hand(other); err != nil {
		t.Fatal(err)
	}
	if err := s.Own(other, "other"); err != nil {
		t.Fatal(err)
	}
	if owner := s.Owner(n); owner != "opener" {
		t.Fatalf("owned by %q", owner)
	}
	if w := s.Waiting("opener"); w != "landing r #1" {
		t.Fatalf("the opener waits on %q", w)
	}
}

// AGT-37: a database from before owners gives each PR handed over the session its history
// says handed it over, or its one linked session.
func TestAnOlderDatabaseGivesEachPRItsHandingSession(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	n := handed(t, s)
	if _, err := s.Note(records.Note{Host: "h", Repo: "o/r", Number: 1, Title: "t", URL: "u", State: "CI running", Detail: "handed over", Session: "one", Pane: "%1"}); err != nil {
		t.Fatal(err)
	}
	read := n
	read.Session, read.Pane = "two", "%2"
	if _, err := s.Note(read); err != nil {
		t.Fatal(err)
	}
	only := records.Note{Host: "h", Repo: "o/r", Number: 2, Title: "t", URL: "u2", State: "CI running", Session: "solo", Pane: "%3"}
	if _, err := s.Note(only); err != nil {
		t.Fatal(err)
	}
	s.Hand(only)
	if _, err := s.db.Exec(`DROP TABLE land_owner`); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	if owner := s.Owner(n); owner != "one" {
		t.Fatalf("the PR handed over is %q's", owner)
	}
	if owner := s.Owner(only); owner != "solo" {
		t.Fatalf("the PR with one session is %q's", owner)
	}
}

func TestAnOlderDatabasesToldFlagCountsForEveryLinkedSession(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	n := handed(t, s)
	read := n
	read.Session, read.Pane = "two", "%2"
	if _, err := s.Note(read); err != nil {
		t.Fatal(err)
	}
	for _, q := range []string{
		`DROP TABLE land_told`,
		`ALTER TABLE landing ADD COLUMN told INTEGER NOT NULL DEFAULT 0`,
		`UPDATE landing SET problem = 'failed', problem_head = 'abc', told = 1`,
	} {
		if _, err := s.db.Exec(q); err != nil {
			t.Fatal(err)
		}
	}
	s.Close()
	s = landingStore(t, path)
	for _, session := range []string{"one", "two"} {
		if p := take(t, s, session); p != "" {
			t.Fatalf("%s heard an old problem again: %q", session, p)
		}
	}
	var told int
	if err := s.db.QueryRow(`SELECT COUNT(*) FROM pragma_table_info('landing') WHERE name = 'told'`).Scan(&told); err != nil || told != 0 {
		t.Fatal("the old told column is still there", told, err)
	}
}

// A session landing several PRs at once waits on the first it handed over, every time
// it's asked, and on the next once that one lands.
func TestASessionLandingSeveralPRsNamesTheFirstHandedOver(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	var notes []records.Note
	for i, repo := range []string{"o/a", "o/b", "o/c"} {
		n := records.Note{Host: "h", Repo: repo, Number: i + 1, Title: "t", URL: "u", State: "CI running", Session: "one", Pane: "%1"}
		if _, err := s.Note(n); err != nil {
			t.Fatal(err)
		}
		if err := s.Hand(n); err != nil {
			t.Fatal(err)
		}
		notes = append(notes, n)
	}
	for range 50 {
		if got := s.Waiting("one"); got != "landing a #1" {
			t.Fatalf("waits on %q", got)
		}
	}
	first := notes[0]
	first.State, first.Session, first.Pane = "closed", "", ""
	if _, err := s.Note(first); err != nil {
		t.Fatal(err)
	}
	for range 50 {
		if got := s.Waiting("one"); got != "landing b #2" {
			t.Fatalf("waits on %q after the first closed", got)
		}
	}
}
