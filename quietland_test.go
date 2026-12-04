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

// chooseContinue has session choose to go on once n lands (ATC-295, SES-465), which holds
// nothing beyond what it waited on already and wakes nobody now.
func chooseContinue(t *testing.T, s *Store, session string, n records.Note) {
	t.Helper()
	before := s.Waiting(session)
	if said, err := s.Continue(session, n); err != nil || said != ContinueLine {
		t.Fatal(said, err)
	}
	if got := s.Waiting(session); got != before {
		t.Fatalf("held on %q after choosing to continue, not %q", got, before)
	}
	if got := take(t, s, session); got != "" {
		t.Fatalf("choosing to continue woke the session: %q", got)
	}
	if !s.Continues(n) {
		t.Fatal("the PR doesn't continue")
	}
}

// A session chooses to continue with no one to approve it, naming a PR it handed over that
// is still in flight: never one it doesn't own, one strip-owner isn't landing, one that
// finished, or none (SES-465).
func TestAContinueNamesAPRTheSessionHasInFlight(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	server := NewServer(s)
	if _, err := server.Dispatch("continue", json.RawMessage(`{"session":"one"}`)); err == nil {
		t.Fatal("a continue naming no PR was taken")
	}
	mine, theirs, landed := handedPR(t, s, "one", 1), handedPR(t, s, "two", 2), handedPR(t, s, "one", 3)
	deliverPR(t, s, landed, quietTicket)
	unhanded := records.Note{Host: "h", Repo: "o/r", Number: 4}
	for _, n := range []records.Note{theirs, landed, unhanded} {
		if said, err := s.Continue("one", n); err == nil {
			t.Fatalf("continued on %s: %q", n.Key(), said)
		}
		if s.Continues(n) {
			t.Fatalf("%s continues", n.Key())
		}
	}
	params, _ := json.Marshal(records.ContinueRequest{Session: "one", Note: mine})
	if said, err := server.Dispatch("continue", params); err != nil || said != ContinueLine {
		t.Fatalf("%q %v", said, err)
	}
	if !s.Continues(mine) || s.Continues(theirs) {
		t.Fatal("not the PR named alone continues")
	}
	params, _ = json.Marshal(records.ContinueRequest{Note: theirs})
	if _, err := server.Dispatch("continue", params); err == nil {
		t.Fatal("a continue with no session was taken")
	}
	if len(s.approvals) != 0 {
		t.Fatalf("continuing filed %+v", s.approvals)
	}
}

// A continue a session chose for all its PRs before they were named (ATC-295) is taken,
// as the store opens, as one on each PR it still has in flight; the table that kept it
// goes (SES-465).
func TestASessionsContinueKeptFromBeforeNamesItsPRsInFlight(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	flying, landed, other := handedPR(t, s, "one", 1), handedPR(t, s, "one", 2), handedPR(t, s, "two", 3)
	deliverPR(t, s, landed, quietTicket)
	if _, err := s.db.Exec(`CREATE TABLE land_continue (session TEXT PRIMARY KEY); INSERT INTO land_continue (session) VALUES ('one')`); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	if !s.Continues(flying) || s.Continues(landed) || s.Continues(other) {
		t.Fatal("not the session's PR in flight alone continues")
	}
	var n int
	if err := s.db.QueryRow(`SELECT count(*) FROM sqlite_master WHERE name = 'land_continue'`).Scan(&n); err != nil || n != 0 {
		t.Fatal("the old table stays", n, err)
	}
	s.Close()
	s = landingStore(t, path)
	if !s.Continues(flying) {
		t.Fatal("a restart lost the continue")
	}
}

// A request to continue kept from when Nelson approved them (AGT-83, ATC-267) is taken
// as the session's choice as the store opens: pending or approved, the session continues
// on each PR it has in flight (SES-465); refused, it doesn't; and none is followed, held
// on or told (ATC-295).
func TestAContinueRequestKeptFromBeforeIsTheSessionsChoice(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	prs := map[string]records.Note{}
	for i, session := range []string{"pending", "approved", "denied"} {
		prs[session] = handedPR(t, s, session, i+1)
	}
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
		if s.Continues(prs[session]) != want {
			t.Errorf("%s continues %v", session, !want)
		}
	}
	if len(s.approvals) != 1 || s.approvals[bg.Key()] == nil {
		t.Fatalf("kept %+v", s.approvals)
	}
	if got := s.Waiting("pending"); got != "Break-glass approval" {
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

// A session that continues on PRs is woken once, when those have all landed, with their
// release records together, not waiting on a PR it didn't name; its window isn't alerted,
// their work package is left open, and the continue ends with that wake.
func TestAContinuingSessionIsWokenOnceWithEveryReleaseRecord(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	first, second, unnamed := handedPR(t, s, "one", 1), handedPR(t, s, "one", 2), handedPR(t, s, "one", 4)
	chooseContinue(t, s, "one", first)
	chooseContinue(t, s, "one", second)
	s.Close()
	s = landingStore(t, path)
	if !s.Continues(first) || !s.Continues(second) || s.Continues(unnamed) {
		t.Fatal("a restart lost the continues")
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
	if told, err := s.Told(tell); !told || err != nil {
		t.Fatal(told, err)
	}
	if s.Continues(first) || s.Continues(second) {
		t.Fatal("a continue outlived its wake")
	}
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("heard %q after the one wake", got)
	}
	for _, r := range ticketRecords(t, s) {
		if r.Close {
			t.Fatalf("a continuing session's work package is closed: %+v", r)
		}
	}

	// The PRs it didn't name land as any other: quietly, their work package closed, the
	// window alerted at the last, however long after (SES-465).
	third := handedPR(t, s, "one", 3)
	for _, n := range []records.Note{unnamed, third} {
		deliverPR(t, s, n, quietTicket)
		if got := take(t, s, "one"); got != "" {
			t.Fatalf("woken with %q by a PR it didn't name", got)
		}
	}
	if got := s.AlertFor(third); got != "one" {
		t.Fatalf("alerted %q", got)
	}
	for _, r := range ticketRecords(t, s) {
		if (r.Key == unnamed.Key() || r.Key == third.Key()) && !r.Close {
			t.Fatalf("a PR it didn't name left its work package open: %+v", r)
		}
	}
}

// A PR that closes without landing is told as ever, and the continue on it ends there.
func TestAContinueEndsWithItsPRClosingUnlanded(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	n := handedPR(t, s, "one", 1)
	chooseContinue(t, s, "one", n)
	closed := n
	closed.State, closed.Session, closed.Pane = "closed", "", ""
	if _, err := s.Note(closed); err != nil {
		t.Fatal(err)
	}
	if got := take(t, s, "one"); !strings.Contains(got, "Closed without landing") {
		t.Fatalf("heard %q", got)
	}
	if s.Continues(n) {
		t.Fatal("the continue outlived its PR")
	}
}

// A PR given to another session leaves its continue behind: that was the giver's choice.
func TestAContinueEndsWhenItsPRIsGiven(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	n := handedPR(t, s, "one", 1)
	chooseContinue(t, s, "one", n)
	if err := s.Give(n, "one", "two"); err != nil {
		t.Fatal(err)
	}
	if s.Continues(n) {
		t.Fatal("the continue went with the PR")
	}
}

// A work package's comment is the post Nelson reads, without at-claude's marks or what
// follows the for-claude line: how each step works and what another program said are the
// session's (SO-12).
func TestTheWorkPackageGetsThePostAlone(t *testing.T) {
	post := "**Release complete**\n\n| | |\n|---|---|\n| upstairspc | tool: failed |\n\n<!-- side-by-side -->\n\n| step | at |\n|---|---|\n| merged | 4:46 PM |\n\n" +
		records.ForClaude + "\n\n| | |\n|---|---|\n| upstairspc failed | download: HTTP 502 |"
	want := "**Release complete**\n\n| | |\n|---|---|\n| upstairspc | tool: failed |\n\n\n| step | at |\n|---|---|\n| merged | 4:46 PM |"
	if got := ticketText(post); got != want {
		t.Fatalf("got %q, want %q", got, want)
	}
}
