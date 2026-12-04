package stripstore

import (
	"cmp"
	"database/sql"
	"encoding/json"
	"fmt"
	"slices"
	"strings"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// An approval is a grant a session asked Nelson for (AGT-74): a scoped grant past owner-guard
// (ATC-293: auth's break-glass request with a scope; a full break-glass is Nelson's to give),
// Azure access, or to continue after its PRs land (AGT-83). The session runs `strip-owner approval`, and strip-owner files it with
// romaine-auth, which prints the request and returns at once. strip-owner keeps it here,
// holds the session on it while it is pending, hands the window the request so it can put
// it to Nelson, and follows it with romaine-auth to its decision. Once decided (approved,
// denied, lapsed undecided, or gone from auth) the session hears it once, and the row
// goes.
//
// A continue request is a wait above the session, not one it is in (ATC-267, Nelson: it
// "doesn't live in the transcript flow"): its window's picker puts it to Nelson, but it
// holds nothing, so the session's turn ends answered and no held block shows it, and an
// approval is not told, since the session has nothing to do with it until the wake it
// asked for, when its PRs have all landed. A refusal or a lapse is still told, as it
// leaves the session to put its notes on the work package. A request is never filed again: a lapsed one stays lapsed. Rows are kept in
// `approvals`, so a restart re-follows what is pending and still tells what was decided.

const approvalSchema = `CREATE TABLE IF NOT EXISTS approvals (
	kind TEXT NOT NULL, id TEXT NOT NULL, session TEXT NOT NULL, approve_url TEXT NOT NULL,
	request_expires_at INTEGER NOT NULL, reason TEXT NOT NULL, minutes INTEGER NOT NULL,
	filed INTEGER NOT NULL, outcome TEXT NOT NULL DEFAULT '', decided_by TEXT NOT NULL DEFAULT '',
	grant_expires_at INTEGER NOT NULL DEFAULT 0, scope TEXT NOT NULL DEFAULT '', PRIMARY KEY (kind, id));`

// approvalColumns adds the scope an older database's approvals don't have (ATC-293): a request
// filed before it is a full break-glass, Azure access or continue, none of which has one.
func approvalColumns(db *sql.DB) error {
	var have int
	if err := db.QueryRow(`SELECT COUNT(*) FROM pragma_table_info('approvals') WHERE name = 'scope'`).Scan(&have); err != nil || have > 0 {
		return err
	}
	_, err := db.Exec(`ALTER TABLE approvals ADD COLUMN scope TEXT NOT NULL DEFAULT ''`)
	return err
}

// Outcomes a decided approval has, as romaine-auth reads them.
const (
	ApprovalApproved = "approved"
	ApprovalDenied   = "denied"
	ApprovalExpired  = "expired"
	ApprovalRevoked  = "revoked"
	// ApprovalGone is strip-owner's own: auth answered that it has no such request, so
	// there is nothing left to follow.
	ApprovalGone = "gone"
)

// Approval is a request filed, as `romaine-auth ... request --no-wait` prints it and as
// `at-claude hold -approval-json` hands it to the window (AGT-74's contracts 1 and 4).
type Approval struct {
	Kind             string `json:"kind"`
	Scope            string `json:"scope,omitempty"`
	ID               string `json:"id"`
	ApproveURL       string `json:"approveUrl"`
	RequestExpiresAt int64  `json:"requestExpiresAt"`
	Reason           string `json:"reason"`
	Minutes          int    `json:"minutes"`
}

// Key names the approval among all of them.
func (a Approval) Key() string { return "approval " + a.Kind + " " + a.ID }

// what is the grant in words: a scoped grant's scope first and alone ("ssh upstairspc",
// ATC-293), "Break-glass" for one with none, "Azure access" or "Continue after landing".
func (a Approval) what() string {
	switch a.Kind {
	case records.ApprovalBreakGlass:
		if a.Scope != "" {
			return a.Scope
		}
	case records.ApprovalAzure:
		return "Azure access"
	case records.ApprovalContinue:
		return "Continue after landing"
	}
	return "Break-glass"
}

// Decision is what `romaine-auth ... wait ID --json` says of a request: its status, who
// decided it and, approved, when the grant ends.
type Decision struct {
	Status         string `json:"status"`
	DecidedBy      string `json:"decidedBy"`
	GrantExpiresAt int64  `json:"grantExpiresAt"`
}

// Decided says the request has its outcome.
func (d Decision) Decided() bool { return d.Status != "" && d.Status != "pending" }

// PendingApproval is an approval and the session that waits on it.
type PendingApproval struct {
	Session string
	Approval
}

type approval struct {
	Approval
	session  string
	filed    int64
	decision Decision // its outcome, Status "" while pending
}

func (a *approval) pending() bool { return !a.decision.Decided() }

// holds says a pending request holds its session: every kind but continue (ATC-267).
func (a *approval) holds() bool { return a.Kind != records.ApprovalContinue }

func (s *Store) loadApprovals() error {
	rows, err := s.db.Query(`SELECT kind, id, session, approve_url, request_expires_at, reason, minutes, filed, outcome, decided_by, grant_expires_at, scope FROM approvals`)
	if err != nil {
		return err
	}
	defer rows.Close()
	for rows.Next() {
		a := &approval{}
		if err := rows.Scan(&a.Kind, &a.ID, &a.session, &a.ApproveURL, &a.RequestExpiresAt, &a.Reason, &a.Minutes, &a.filed,
			&a.decision.Status, &a.decision.DecidedBy, &a.decision.GrantExpiresAt, &a.Scope); err != nil {
			return err
		}
		s.approvals[a.Key()] = a
	}
	return rows.Err()
}

// AddApproval keeps a's request, filed now for session, as pending. A session waits on one
// request of a kind at a time: a second is refused before it is filed (PendingKind).
func (s *Store) AddApproval(session string, a Approval, filed int64) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	if _, ok := s.approvals[a.Key()]; ok {
		return fmt.Errorf("%s %s is recorded already", a.Kind, a.ID)
	}
	if _, err := s.db.Exec(`INSERT INTO approvals (kind, id, session, approve_url, request_expires_at, reason, minutes, filed, scope) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)`,
		a.Kind, a.ID, session, a.ApproveURL, a.RequestExpiresAt, a.Reason, a.Minutes, filed, a.Scope); err != nil {
		return err
	}
	s.approvals[a.Key()] = &approval{Approval: a, session: session, filed: filed}
	return nil
}

// PendingKind is session's request of kind still waiting on its decision, if any.
func (s *Store) PendingKind(session, kind string) (Approval, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for _, a := range s.pendingFor(session) {
		if a.Kind == kind {
			return a.Approval, true
		}
	}
	return Approval{}, false
}

// PendingApprovals is every request waiting on its decision, for strip-owner to follow.
func (s *Store) PendingApprovals() []PendingApproval {
	s.mu.Lock()
	defer s.mu.Unlock()
	var out []PendingApproval
	for _, a := range s.approvals {
		if a.pending() {
			out = append(out, PendingApproval{a.session, a.Approval})
		}
	}
	slices.SortFunc(out, func(a, b PendingApproval) int { return strings.Compare(a.Key(), b.Key()) })
	return out
}

// Decide records a's outcome, and says whether that is news: a request already decided,
// or one no longer here, keeps what it has. A decision still pending records nothing.
// An approved continue request has its session go on after its PRs land (land.go), and
// goes untold: the wake it asked for is the session's next word of it (ATC-267).
func (s *Store) Decide(a Approval, d Decision) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r := s.approvals[a.Key()]
	if r == nil || !r.pending() || !d.Decided() {
		return false, nil
	}
	if _, err := s.db.Exec(`UPDATE approvals SET outcome = ?, decided_by = ?, grant_expires_at = ? WHERE kind = ? AND id = ?`,
		d.Status, d.DecidedBy, d.GrantExpiresAt, a.Kind, a.ID); err != nil {
		return false, err
	}
	r.decision = d
	if r.Kind == records.ApprovalContinue && d.Status == ApprovalApproved {
		if err := s.setContinue(r.session, true); err != nil {
			return true, err
		}
		return true, s.dropApproval(r)
	}
	return true, nil
}

// dropApproval ends a decided request: it goes from the table and the records. Callers
// hold mu.
func (s *Store) dropApproval(a *approval) error {
	if _, err := s.db.Exec(`DELETE FROM approvals WHERE kind = ? AND id = ?`, a.Kind, a.ID); err != nil {
		return err
	}
	delete(s.approvals, a.Key())
	return nil
}

// pendingFor is session's requests waiting on their decision, the first filed first.
// Callers hold mu.
func (s *Store) pendingFor(session string) []*approval {
	var out []*approval
	for _, a := range s.approvals {
		if a.session == session && a.pending() {
			out = append(out, a)
		}
	}
	slices.SortFunc(out, func(a, b *approval) int {
		return cmp.Or(cmp.Compare(a.filed, b.filed), strings.Compare(a.Key(), b.Key()))
	})
	return out
}

// WindowApproval is the request session's window puts to Nelson, the first filed of those
// pending, as at-claude hold's -approval-json takes it; "" for none.
func (s *Store) WindowApproval(session string) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	pending := s.pendingFor(session)
	if len(pending) == 0 {
		return ""
	}
	b, err := json.Marshal(pending[0].Approval)
	if err != nil {
		return ""
	}
	return string(b)
}

// approvalHold is what @claude-hold says of session's first pending request that holds
// it, "" for none. Callers hold mu.
func (s *Store) approvalHold(session string) string {
	for _, a := range s.pendingFor(session) {
		if a.holds() {
			return a.Kind + " approval"
		}
	}
	return ""
}

// approvalPosts are session's pending requests that hold it as the held block shows
// each: its post alone, and its row in a table of more than one thing.
func (s *Store) approvalPosts(session string, now time.Time) (posts, rows []string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for _, a := range s.pendingFor(session) {
		if !a.holds() {
			continue
		}
		posts = append(posts, approvalPost(a.Approval, now))
		rows = append(rows, "| "+approvalLink(a.Approval)+" | waiting for Nelson's decision |")
	}
	return posts, rows
}

// approvalPost is the held block's post for a pending request, in AGT-45's form: what it
// asks for, why, the request linked to its page, when it lapses, and what it waits for.
func approvalPost(a Approval, now time.Time) string {
	x := records.NoticeHeaded(a.what() + " requested")
	x.Text("reason", a.Reason)
	x.Row("request", approvalLink(a))
	if a.RequestExpiresAt > 0 {
		x.Row("lapses at", records.ClockAt(a.RequestExpiresAt, now))
	}
	x.Row("waiting for", "Nelson to approve or deny it")
	return x.String()
}

// approvalLink is the request by what it grants, linked to the page that decides it.
func approvalLink(a Approval) string {
	name := a.what()
	if a.Minutes > 0 {
		name += fmt.Sprintf(" for %d minutes", a.Minutes)
	}
	return records.Link(name, a.ApproveURL)
}

// approvalNext is session's first decided request it hasn't heard, if any.
func (s *Store) approvalNext(session string, now time.Time) (Tell, bool) {
	var first *approval
	for _, a := range s.approvals {
		if a.session == session && !a.pending() && (first == nil || a.filed < first.filed) {
			first = a
		}
	}
	if first == nil {
		return Tell{}, false
	}
	return Tell{Session: session, Text: approvalOutcome(first, now), key: first.Key(), approval: true}, true
}

// approvalTold ends the request t told of: it was heard, so it goes.
func (s *Store) approvalTold(t Tell) (bool, error) {
	a := s.approvals[t.key]
	if a == nil || a.session != t.Session || a.pending() {
		return false, nil
	}
	if err := s.dropApproval(a); err != nil {
		return false, err
	}
	return true, nil
}

// continueRefused is what a continue request not approved leaves the session with.
const continueRefused = " A clean landing closes the PR's work package and doesn't wake this session: its notes go on the work package now."

// approvalOutcome is the one line a session hears of its request's decision.
func approvalOutcome(a *approval, now time.Time) string {
	line := grantOutcome(a, now)
	if a.Kind == records.ApprovalContinue && a.decision.Status != ApprovalApproved {
		line += continueRefused
	}
	return line
}

// grantOutcome is the decision in words, with what an approved grant lets the session do.
func grantOutcome(a *approval, now time.Time) string {
	what, d := a.what(), a.decision
	by := ""
	if d.DecidedBy != "" {
		by = " by " + d.DecidedBy
	}
	switch d.Status {
	case ApprovalApproved:
		if a.Kind == records.ApprovalContinue {
			return what + " approved" + by + ": strip-owner wakes this session once, when its PRs have all landed, with their release records together, and leaves their work package open."
		}
		line := what + " approved" + by
		if d.GrantExpiresAt > 0 {
			line += " until " + records.ClockAt(d.GrantExpiresAt, now)
		}
		if a.Kind == records.ApprovalAzure {
			return line + ": run `romaine-auth azure login` to sign the Azure CLI in."
		}
		if a.Scope != "" {
			return line + ": owner-guard lets this session's calls within it past while it lasts."
		}
		return line + ": owner-guard lets this session past while it lasts."
	case ApprovalDenied:
		return what + " request denied" + by + "."
	case ApprovalGone:
		return what + " request " + a.ID + " ended: auth no longer has it, and strip-owner doesn't file it again."
	case ApprovalExpired:
		line := what + " request lapsed undecided"
		if a.RequestExpiresAt > 0 {
			line += " at " + records.ClockAt(a.RequestExpiresAt, now)
		}
		return line + "; strip-owner doesn't file it again."
	}
	return what + " request " + d.Status + by + "."
}
