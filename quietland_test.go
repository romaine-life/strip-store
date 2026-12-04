package stripstore

import (
	"encoding/json"
	"path/filepath"
	"strings"
	"testing"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// AGT-83: a clean landing wakes nobody. These are a session's PRs, each linking the same
// work package, as handed over by session one.

const quietTicket = "https://openproject.home.romaine.life/wp/AGT-83"

// handedPR hands over PR number for session.
func handedPR(t *testing.T, s *Store, session string, number int) records.Note {
	t.Helper()
	n := records.Note{Host: "h", Repo: "o/r", Number: number, Title: "t" + string(rune('0'+number)), URL: "u" + string(rune('0'+number)), State: "CI running", Session: session, Pane: "%1"}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if err := s.Hand(n); err != nil {
		t.Fatal(err)
	}
	return n
}

// deliverPR merges n and has its delivery done, linking ticket.
func deliverPR(t *testing.T, s *Store, n records.Note, ticket string) {
	t.Helper()
	merged := n
	merged.State, merged.Session, merged.Pane = "merged", "", ""
	if _, err := s.Note(merged); err != nil {
		t.Fatal(err)
	}
	done := records.Delivery{Done: true, Ticket: ticket, Targets: []records.Target{{Repo: n.Repo, Tag: "v1.0." + string(rune('0'+n.Number)), Released: true, Followed: true, Done: true}}}
	if news, err := s.Deliver(merged, done, ""); !news || err != nil {
		t.Fatal(news, err)
	}
}

// chooseContinue has session choose to go on after its PRs land (ATC-295), which holds
// nothing beyond what it waited on already and wakes nobody now.
func chooseContinue(t *testing.T, s *Store, session string) {
	t.Helper()
	before := s.Waiting(session)
	if _, err := s.Continue(session); err != nil {
		t.Fatal(err)
	}
	if got := s.Waiting(session); got != before {
		t.Fatalf("held on %q after choosing to continue, not %q", got, before)
	}
	if got := take(t, s, session); got != "" {
		t.Fatalf("choosing to continue woke the session: %q", got)
	}
	if !s.Continues(session) {
		t.Fatal("the session doesn't continue")
	}
}

// A session chooses to continue with no one to approve it, and hears what it will get:
// said as it stands, with a PR in flight or none yet (ATC-295).
func TestContinuingSaysWhatTheSessionWillHear(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	server := NewServer(s)
	said, err := server.Dispatch("continue", json.RawMessage(`{"session":"one"}`))
	if err != nil || said != "This session has no PR in flight: "+ContinueLine {
		t.Fatalf("%q %v", said, err)
	}
	handedPR(t, s, "two", 1)
	if said, err := s.Continue("two"); err != nil || said != ContinueLine {
		t.Fatalf("%q %v", said, err)
	}
	if !s.Continues("one") || !s.Continues("two") {
		t.Fatal("a session that chose to continue doesn't")
	}
	if _, err := server.Dispatch("continue", json.RawMessage(`{}`)); err == nil {
		t.Fatal("a continue with no session was taken")
	}
	if len(s.approvals) != 0 {
		t.Fatalf("continuing filed %+v", s.approvals)
	}
}

// A request to continue kept from when Nelson approved them (AGT-83, ATC-267) is taken
// as the session's choice as the store opens: pending or approved, the session continues;
// refused, it doesn't; and none is followed, held on or told (ATC-295).
func TestAContinueRequestKeptFromBeforeIsTheSessionsChoice(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	for i, c := range []struct {
		session string
		d       Decision
	}{{"pending", Decision{}}, {"approved", Decision{Status: ApprovalApproved}}, {"denied", Decision{Status: ApprovalDenied}}} {
		a := Approval{Kind: "continue", ID: "ct" + c.session, Reason: "why"}
		if err := s.AddApproval(c.session, a, int64(i)); err != nil {
			t.Fatal(err)
		}
		if c.d.Decided() {
			if _, err := s.Decide(a, c.d); err != nil {
				t.Fatal(err)
			}
		}
	}
	bg := Approval{Kind: records.ApprovalBreakGlass, ID: "bg9", Reason: "r"}
	if err := s.AddApproval("pending", bg, 9); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	for session, want := range map[string]bool{"pending": true, "approved": true, "denied": false} {
		if s.Continues(session) != want {
			t.Errorf("%s continues %v", session, !want)
		}
	}
	if len(s.approvals) != 1 || s.approvals[bg.Key()] == nil {
		t.Fatalf("kept %+v", s.approvals)
	}
	if got := s.Waiting("pending"); got != "break-glass approval" {
		t.Fatalf("held on %q", got)
	}
	if got := take(t, s, "denied"); got != "" {
		t.Fatalf("a refused request was told: %q", got)
	}
}

func ticketRecords(t *testing.T, s *Store) []TicketRecord {
	t.Helper()
	all, err := s.TicketRecords()
	if err != nil {
		t.Fatal(err)
	}
	return all
}

// A session's PRs land without waking it; its window is alerted once, when its last PR in
// flight is delivered, and each release record is kept for the work package, to close it.
func TestACleanLandingWakesNobodyAndAlertsOnceAtTheLast(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	first, second := handedPR(t, s, "one", 1), handedPR(t, s, "one", 2)
	if got := s.Waiting("one"); got != "landing r #1" {
		t.Fatalf("held on %q while its PRs land", got)
	}

	deliverPR(t, s, first, quietTicket)
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("a clean landing woke the session: %q", got)
	}
	if got := s.AlertFor(first); got != "" {
		t.Fatalf("alerted %q with another PR in flight", got)
	}
	// Each clean landing's release record shows in its window, the first too (SES-360).
	if session, post := s.ShowFor(first); session != "one" || !strings.HasPrefix(post, "**Release complete**") || !strings.Contains(post, "| ticket | [AGT-83]("+quietTicket+") |") {
		t.Fatalf("the first landing shows %q in %q's window", post, session)
	}
	if got := s.Waiting("one"); got != "landing r #2" {
		t.Fatalf("held on %q with its second PR in flight", got)
	}

	deliverPR(t, s, second, quietTicket)
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("the last landing woke the session: %q", got)
	}
	if got := s.AlertFor(second); got != "one" {
		t.Fatalf("the last landing alerted %q, not the session", got)
	}
	if got := s.AlertFor(first); got != "one" {
		t.Fatalf("the first PR, delivered, names %q once none is in flight", got)
	}
	if got := s.Waiting("one"); got != "" {
		t.Fatalf("held on %q with every PR landed", got)
	}

	all := ticketRecords(t, s)
	if len(all) != 2 {
		t.Fatalf("records %+v", all)
	}
	for _, r := range all {
		if r.Ticket != quietTicket || r.ID() != "AGT-83" || !r.Close || r.Commented {
			t.Fatalf("record %+v", r)
		}
		if !strings.HasPrefix(r.Text, "**Release complete**") || strings.Contains(r.Text, "<!--") || !strings.Contains(r.Text, "| ticket | [AGT-83]("+quietTicket+") |") {
			t.Fatalf("the work package's comment is %q", r.Text)
		}
	}

	// A restart keeps what is left to write, and what it wrote.
	if err := s.TicketCommented(first.Key()); err != nil {
		t.Fatal(err)
	}
	if err := s.TicketRecorded(second.Key()); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	if all := ticketRecords(t, s); len(all) != 1 || all[0].Key != first.Key() || !all[0].Commented {
		t.Fatalf("after a restart, records %+v", all)
	}
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("a restart told the landing: %q", got)
	}
}

// A PR closed without landing still wakes its session, and alerts nobody; a PR linking no
// work package keeps no record.
func TestAPRClosedWithoutLandingStillWakes(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	closed, landed := handedPR(t, s, "one", 1), handedPR(t, s, "one", 2)
	deliverPR(t, s, landed, "")
	gone := closed
	gone.State, gone.Session, gone.Pane = "closed", "", ""
	if _, err := s.Note(gone); err != nil {
		t.Fatal(err)
	}
	if got := take(t, s, "one"); !strings.HasPrefix(got, "**Closed without landing**") {
		t.Fatalf("heard %q", got)
	}
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("heard %q after the close", got)
	}
	if s.Quiet(closed.Key()) || !s.Quiet(landed.Key()) {
		t.Fatal("a close is told under its own key, and a landing under none")
	}
	if got := s.AlertFor(closed); got != "" {
		t.Fatalf("a close alerted %q", got)
	}
	if session, post := s.ShowFor(closed); session != "" || post != "" {
		t.Fatalf("a close shows %q in %q's window", post, session)
	}
	if session, _ := s.ShowFor(landed); session != "one" {
		t.Fatalf("a landing linking no work package shows in %q's window", session)
	}
	if all := ticketRecords(t, s); len(all) != 0 {
		t.Fatalf("records %+v for a PR linking no work package", all)
	}
}

// A session that continues is woken once, when its PRs have all landed, with every release
// record together; its window isn't alerted, its work package is left open, and the
// continue ends with that wake.
func TestAContinuingSessionIsWokenOnceWithEveryReleaseRecord(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	chooseContinue(t, s, "one")
	first, second := handedPR(t, s, "one", 1), handedPR(t, s, "one", 2)
	s.Close()
	s = landingStore(t, path)
	if !s.Continues("one") {
		t.Fatal("a restart lost the continue")
	}

	deliverPR(t, s, second, quietTicket)
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("woken with %q while a PR is in flight", got)
	}
	deliverPR(t, s, first, quietTicket)
	if got := s.AlertFor(first); got != "" {
		t.Fatalf("a continuing session's window was alerted: %q", got)
	}
	if session, post := s.ShowFor(first); session != "" || post != "" {
		t.Fatalf("a continuing session's window shows %q in %q's; its wake tells it", post, session)
	}
	tell, ok, err := s.Next("one")
	if !ok || err != nil || tell.Key() != LandedKey {
		t.Fatalf("%+v %v %v", tell, ok, err)
	}
	posts := strings.Split(tell.Text, "\n\n**Release complete**")
	if len(posts) != 2 || !strings.HasPrefix(posts[0], "**Release complete**") || !strings.Contains(posts[0], "v1.0.1") || !strings.Contains(posts[1], "v1.0.2") {
		t.Fatalf("not both records, first handed over first: %q", tell.Text)
	}
	if !strings.Contains(posts[0], "| continues |") || !strings.Contains(posts[1], "| continues |") {
		t.Fatalf("a record doesn't say the session continues: %q", tell.Text)
	}
	// Nelson sees both records, above the one for-claude line; the session alone reads
	// that he has them, and what it does next (SES-465).
	shown, claude, found := strings.Cut(tell.Text, records.ForClaude)
	if !found || strings.Count(shown, "**Release complete**") != 2 || strings.Contains(claude, "**Release complete**") || !strings.HasSuffix(claude, "| next | "+LandedNext+" |") {
		t.Fatalf("not both records above the session's rows, ending with what it does next: %q", tell.Text)
	}
	if told, err := s.Told(tell); !told || err != nil {
		t.Fatal(told, err)
	}
	if s.Continues("one") {
		t.Fatal("the continue outlived its wake")
	}
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("heard %q after the one wake", got)
	}
	for _, r := range ticketRecords(t, s) {
		if r.Close {
			t.Fatalf("a continuing session's work package is closed: %+v", r)
		}
	}

	// Its next PR lands as any other: quietly, alerting its window.
	third := handedPR(t, s, "one", 3)
	deliverPR(t, s, third, quietTicket)
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("woken with %q after the continue ended", got)
	}
	if got := s.AlertFor(third); got != "one" {
		t.Fatalf("alerted %q", got)
	}
}

// Choosing to continue after a PR landed doesn't bring that landing back.
func TestContinuingLaterDoesntReplayALanding(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	deliverPR(t, s, handedPR(t, s, "one", 1), quietTicket)
	chooseContinue(t, s, "one")
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("heard %q of a landing from before the continue", got)
	}
	deliverPR(t, s, handedPR(t, s, "one", 2), quietTicket)
	if got := take(t, s, "one"); !strings.Contains(got, "v1.0.2") || strings.Contains(got, "v1.0.1") {
		t.Fatalf("heard %q", got)
	}
}
