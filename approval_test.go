package stripstore

import (
	"encoding/json"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// AGT-74: a grant a session asked for holds it while pending, through a restart, shows in
// its held block as the request's post with its link, goes to its window as JSON, and once
// decided holds nothing and is heard once, in one line.
func TestAnApprovalHoldsItsSessionUntilDecidedAndIsHeardOnce(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	lapses := time.Now().Add(30 * time.Minute).Unix()
	a := Approval{Kind: records.ApprovalBreakGlass, ID: "bg1", ApproveURL: "https://auth.romaine.life/break-glass/bg1", RequestExpiresAt: lapses, Reason: "restart *argo*", Minutes: 60}
	if err := s.AddApproval("one", a, 100); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	server := NewServer(s)

	if got := s.Waiting("one"); got != "break-glass approval" {
		t.Fatalf("held on %q", got)
	}
	if got := s.Waiting("two"); got != "" {
		t.Fatalf("another session is held on %q", got)
	}
	post := server.WaitingOn("one", time.Now())
	for _, want := range []string{
		"**Break-glass requested**",
		`| reason | restart \*argo\* |`,
		"| request | [Break-glass for 60 minutes](https://auth.romaine.life/break-glass/bg1) |",
		"| lapses at | " + records.ClockAt(lapses, time.Now()) + " |",
		"| waiting for | Nelson to approve or deny it |",
	} {
		if !strings.Contains(post, want) {
			t.Fatalf("the held block lacks %q:\n%s", want, post)
		}
	}
	var sent Approval
	if err := json.Unmarshal([]byte(s.WindowApproval("one")), &sent); err != nil || sent != a {
		t.Fatalf("the window gets %+v %v", sent, err)
	}
	if pending := s.PendingApprovals(); len(pending) != 1 || pending[0].Session != "one" || pending[0].Approval != a {
		t.Fatalf("pending %+v", pending)
	}
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("heard %q while pending", got)
	}

	if news, err := s.Decide(a, Decision{Status: "pending"}); news || err != nil {
		t.Fatalf("a pending read decided it: %v %v", news, err)
	}
	until := time.Now().Add(time.Hour).Unix()
	if news, err := s.Decide(a, Decision{Status: ApprovalApproved, DecidedBy: "nelson@romaine.life", GrantExpiresAt: until}); !news || err != nil {
		t.Fatalf("%v %v", news, err)
	}
	if news, _ := s.Decide(a, Decision{Status: ApprovalDenied}); news {
		t.Fatal("a decided request was decided again")
	}
	if got := s.Waiting("one"); got != "" {
		t.Fatalf("still held on %q once decided", got)
	}
	if got := server.WaitingOn("one", time.Now()); got != "" {
		t.Fatalf("held block %q once decided", got)
	}
	if got := s.WindowApproval("one"); got != "" {
		t.Fatalf("the window still gets %q", got)
	}
	s.Close()
	s = landingStore(t, path)
	want := "Break-glass approved by nelson@romaine.life until " + records.ClockAt(until, time.Now()) + ": owner-guard lets this session past while it lasts."
	if got := take(t, s, "one"); got != want {
		t.Fatalf("heard %q, want %q", got, want)
	}
	if got := take(t, s, "one"); got != "" {
		t.Fatalf("heard again: %q", got)
	}
	if len(s.approvals) != 0 {
		t.Fatalf("a heard request was kept: %+v", s.approvals)
	}
}

// What a session hears of each outcome, in one line, with nothing filed again.
func TestEachOutcomeIsOneLine(t *testing.T) {
	now := time.Now()
	lapsed := now.Add(-time.Minute).Unix()
	for _, c := range []struct {
		kind string
		d    Decision
		want string
	}{
		{records.ApprovalAzure, Decision{Status: ApprovalApproved, DecidedBy: "n"}, "Azure access approved by n: run `romaine-auth azure login` to sign the Azure CLI in."},
		{records.ApprovalBreakGlass, Decision{Status: ApprovalDenied, DecidedBy: "n"}, "Break-glass request denied by n."},
		{records.ApprovalAzure, Decision{Status: ApprovalExpired}, "Azure access request lapsed undecided at " + records.ClockAt(lapsed, now) + "; strip-owner doesn't file it again."},
		{records.ApprovalBreakGlass, Decision{Status: ApprovalRevoked, DecidedBy: "n"}, "Break-glass request revoked by n."},
		{records.ApprovalBreakGlass, Decision{Status: ApprovalGone}, "Break-glass request bg7 ended: auth no longer has it, and strip-owner doesn't file it again."},
	} {
		got := approvalOutcome(&approval{Approval: Approval{Kind: c.kind, ID: "bg7", RequestExpiresAt: lapsed}, decision: c.d}, now)
		if got != c.want || strings.Contains(got, "\n") {
			t.Errorf("%s %s: %q, want %q", c.kind, c.d.Status, got, c.want)
		}
	}
}

// A request beside a PR is one row of the held block's table, linked.
func TestAnApprovalBesideAPRIsATableRow(t *testing.T) {
	s := landingStore(t, filepath.Join(t.TempDir(), "state.db"))
	server := NewServer(s)
	handed(t, s)
	if err := s.AddApproval("one", Approval{Kind: records.ApprovalAzure, ID: "az1", ApproveURL: "https://a/az1", Reason: "r"}, 1); err != nil {
		t.Fatal(err)
	}
	got := server.WaitingOn("one", time.Now())
	if !strings.HasPrefix(got, "**Waiting on 2 things**") || !strings.Contains(got, "| [Azure access](https://a/az1) | waiting for Nelson's decision |") {
		t.Fatalf("%s", got)
	}
}

// ATC-293: a scoped grant is auth's break-glass request with a scope. It is kept through a
// restart, goes to the window with its scope, and is shown and heard by its scope first.
func TestAScopedGrantIsShownByItsScope(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	a := Approval{Kind: records.ApprovalBreakGlass, Scope: "ssh upstairspc", ID: "bg2", ApproveURL: "https://auth.romaine.life/break-glass/bg2", Reason: "read its logs", Minutes: 60}
	if err := s.AddApproval("one", a, 100); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	post := NewServer(s).WaitingOn("one", time.Now())
	for _, want := range []string{
		"**ssh upstairspc requested**",
		"| request | [ssh upstairspc for 60 minutes](https://auth.romaine.life/break-glass/bg2) |",
	} {
		if !strings.Contains(post, want) {
			t.Fatalf("the held block lacks %q:\n%s", want, post)
		}
	}
	window := s.WindowApproval("one")
	var sent Approval
	if err := json.Unmarshal([]byte(window), &sent); err != nil || sent != a || !strings.Contains(window, `"kind":"break-glass","scope":"ssh upstairspc"`) {
		t.Fatalf("the window gets %s", window)
	}
	until := time.Now().Add(time.Hour).Unix()
	if _, err := s.Decide(a, Decision{Status: ApprovalApproved, DecidedBy: "n", GrantExpiresAt: until}); err != nil {
		t.Fatal(err)
	}
	want := "ssh upstairspc approved by n until " + records.ClockAt(until, time.Now()) + ": owner-guard lets this session's calls within it past while it lasts."
	if got := take(t, s, "one"); got != want {
		t.Fatalf("heard %q, want %q", got, want)
	}
	denied := approvalOutcome(&approval{Approval: a, decision: Decision{Status: ApprovalDenied, DecidedBy: "n"}}, time.Now())
	if denied != "ssh upstairspc request denied by n." {
		t.Fatalf("denied: %q", denied)
	}
}

// A database from before scopes gains the column as it opens, its requests read with none.
func TestAnOlderDatabaseGainsTheScope(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s := landingStore(t, path)
	if err := s.AddApproval("one", Approval{Kind: records.ApprovalBreakGlass, ID: "old", ApproveURL: "https://a/old", Reason: "r"}, 1); err != nil {
		t.Fatal(err)
	}
	if _, err := s.db.Exec(`ALTER TABLE approvals DROP COLUMN scope`); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	if p := s.PendingApprovals(); len(p) != 1 || p[0].ID != "old" || p[0].Scope != "" {
		t.Fatalf("pending %+v", p)
	}
	if err := s.AddApproval("two", Approval{Kind: records.ApprovalBreakGlass, Scope: "cluster", ID: "new", ApproveURL: "https://a/new", Reason: "r"}, 2); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s = landingStore(t, path)
	if p, ok := s.PendingKind("two", records.ApprovalBreakGlass); !ok || p.Scope != "cluster" {
		t.Fatalf("the scoped request reads %+v %v", p, ok)
	}
}
