package stripstore

import (
	"encoding/json"
	"path/filepath"
	"strings"
	"testing"
	"time"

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

// approveContinue has Nelson approve session's continue request, which holds nothing
// beyond what the session waited on already and is never told (ATC-267).
func approveContinue(t *testing.T, s *Store, session string) {
	t.Helper()
	before := s.Waiting(session)
	a := Approval{Kind: records.ApprovalContinue, ID: "ct1", ApproveURL: "https://auth.romaine.life/continue/ct1", Reason: "a follow-up needs it live"}
	if err := s.AddApproval(session, a, 100); err != nil {
		t.Fatal(err)
	}
	if got := s.Waiting(session); got != before {
		t.Fatalf("held on %q while the request is pending, not %q", got, before)
	}
	if news, err := s.Decide(a, Decision{Status: ApprovalApproved, DecidedBy: "nelson@romaine.life"}); !news || err != nil {
		t.Fatal(news, err)
	}
	if got := take(t, s, session); got != "" {
		t.Fatalf("an approval woke the session: %q", got)
	}
	if !s.Continues(session) {
		t.Fatal("an approved request doesn't continue")
	}
}

// A continue request waits above the session (ATC-267): pending, its window gets it to
// put to Nelson, but it holds the session on nothing and no held block shows it, and
// approved it goes without a word, through a restart too.
func TestAContinueRequestHoldsNothingAndItsApprovalIsUntold(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	a := Approval{Kind: records.ApprovalContinue, ID: "ct3", ApproveURL: "https://auth.romaine.life/continue/ct3", Reason: "why"}
	if err := s.AddApproval("one", a, 100); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	server := NewServer(s)
	if got := s.Waiting("one"); got != "" {
		t.Fatalf("held on %q", got)
	}
	if got := server.WaitingOn("one", time.Now()); got != "" {
		t.Fatalf("held block %q", got)
	}
	var sent Approval
	if err := json.Unmarshal([]byte(s.WindowApproval("one")), &sent); err != nil || sent != a {
		t.Fatalf("the window gets %+v %v", sent, err)
	}
	if pending := s.PendingApprovals(); len(pending) != 1 || pending[0].Approval != a {
		t.Fatalf("pending %+v", pending)
	}
	if news, err := s.Decide(a, Decision{Status: ApprovalApproved, DecidedBy: "n"}); !news || err != nil {
		t.Fatal(news, err)
	}
	s.Close()
	s = landingStore(t, path)
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("heard %q", got)
	}
	if got := s.WindowApproval("one"); got != "" {
		t.Fatalf("the window still gets %q", got)
	}
	if len(s.approvals) != 0 || !s.Continues("one") {
		t.Fatalf("kept %+v, continues %v", s.approvals, s.Continues("one"))
	}

	// Beside a request that does hold it, only that one holds it and shows.
	bg := Approval{Kind: records.ApprovalBreakGlass, ID: "bg9", Reason: "r"}
	ct := Approval{Kind: records.ApprovalContinue, ID: "ct4", Reason: "r"}
	if err := s.AddApproval("two", ct, 1); err != nil {
		t.Fatal(err)
	}
	if err := s.AddApproval("two", bg, 2); err != nil {
		t.Fatal(err)
	}
	if got := s.Waiting("two"); got != "break-glass approval" {
		t.Fatalf("held on %q", got)
	}
	if got := NewServer(s).WaitingOn("two", time.Now()); !strings.HasPrefix(got, "**Break-glass requested**") {
		t.Fatalf("held block %q", got)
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
	approveContinue(t, s, "one")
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

// A continue approved after a PR landed doesn't bring that landing back.
func TestAContinueApprovedLaterDoesntReplayALanding(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	deliverPR(t, s, handedPR(t, s, "one", 1), quietTicket)
	approveContinue(t, s, "one")
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("heard %q of a landing from before the continue", got)
	}
	deliverPR(t, s, handedPR(t, s, "one", 2), quietTicket)
	if got := take(t, s, "one"); !strings.Contains(got, "v1.0.2") || strings.Contains(got, "v1.0.1") {
		t.Fatalf("heard %q", got)
	}
}

// A continue request refused, or never decided, leaves the session as any other, told
// that its notes go on the work package now; one takes no minutes.
func TestARefusedContinueSaysTheNotesGoOnTheWorkPackage(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	a := Approval{Kind: records.ApprovalContinue, ID: "ct2", Reason: "why"}
	if err := s.AddApproval("one", a, 100); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Decide(a, Decision{Status: ApprovalDenied, DecidedBy: "nelson@romaine.life"}); err != nil {
		t.Fatal(err)
	}
	if s.Continues("one") {
		t.Fatal("a refused request continues")
	}
	want := "Continue after landing request denied by nelson@romaine.life." + continueRefused
	if got := take(t, s, "one"); got != want {
		t.Fatalf("heard %q, wanted %q", got, want)
	}
	if err := (records.ApprovalRequest{Session: "one", Kind: records.ApprovalContinue, Reason: "why", Minutes: 30}).Check(); err == nil {
		t.Fatal("a continue request took minutes")
	}
	if err := (records.ApprovalRequest{Session: "one", Kind: records.ApprovalContinue, Reason: "why"}).Check(); err != nil {
		t.Fatal(err)
	}
}
