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
// or Azure access. The session runs `strip-owner approval`, and strip-owner files it with
// romaine-auth, which prints the request and returns at once. strip-owner keeps it here,
// holds the session on it while it is pending, hands the window the request so it can put
// it to Nelson, and follows it with romaine-auth to its decision. Once decided (approved,
// denied, lapsed undecided, or gone from auth) the session hears it once, and the row
// goes. A request is never filed again: a lapsed one stays lapsed. Rows are kept in
// `approvals`, so a restart re-follows what is pending and still tells what was decided.
//
// Going on after its PRs land was a kind of approval too (AGT-83, ATC-267) until a session
// could choose it itself (Store.Continue, ATC-295); a request of that kind still kept is
// taken as the session's choice as the store opens, and goes.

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
// ATC-293), "Break-glass" for one with none, or "Azure access".
func (a Approval) what() string {
	switch a.Kind {
	case records.ApprovalBreakGlass:
		if a.Scope != "" {
			return a.Scope
		}
	case records.ApprovalAzure:
		return "Azure access"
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

// approvalContinue is the kind a request to go on after landing had before a session
// chose it itself (ATC-295).
const approvalContinue = "continue"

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
	if err := rows.Err(); err != nil {
		return err
	}
	if err := s.takeContinueRequests(); err != nil {
		return err
	}
	return s.takeSessionContinues()
}

// takeContinueRequests turns each request to go on after landing, kept from before a
// session chose it itself (ATC-295), into that choice: one pending or approved continues
// its session on each PR it has in flight (SES-465), and every one goes, a refused one
// untold.
func (s *Store) takeContinueRequests() error {
	for _, a := range s.approvals {
		if a.Kind != approvalContinue {
			continue
		}
		if a.pending() || a.decision.Status == ApprovalApproved {
			if err := s.continueInFlight(a.session); err != nil {
				return err
			}
		}
		if err := s.dropApproval(a); err != nil {
			return err
		}
	}
	return nil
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

// approvalHold is what @claude-hold says of session's first pending request, the grant in
// words ("ssh upstairspc approval", "Azure access approval"), never its kind's slug (SO-12);
// "" for none. Callers hold mu.
func (s *Store) approvalHold(session string) string {
	if pending := s.pendingFor(session); len(pending) > 0 {
		return pending[0].what() + " approval"
	}
	return ""
}

// approvalPosts are session's pending requests as the held block shows each: its post
// alone, and its row in a table of more than one thing.
func (s *Store) approvalPosts(session string, now time.Time) (posts, rows []string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for _, a := range s.pendingFor(session) {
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
	return Tell{Session: session, Text: grantOutcome(first, now), key: first.Key(), approval: true}, true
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

// grantOutcome is what a session hears of its request's decision, which Nelson reads in the
// window as a notice (SO-12): the grant and its decision as the heading, then when it ends
// or lapsed and why it was asked; what the session does with it, and that a request isn't
// filed again, are the Claude rows. It names no request id, which means nothing to Nelson,
// and not who decided, since Nelson decides every request: "Approved break-glass
// bg_oUSwlTHg_8xnEpqE as nelson@romaine.life" was the text he called non-human.
func grantOutcome(a *approval, now time.Time) string {
	what, d := a.what(), a.decision
	var x *records.Notice
	switch d.Status {
	case ApprovalApproved:
		x = records.NoticeHeaded(what + " approved")
		if d.GrantExpiresAt > 0 {
			x.Row("until", records.ClockAt(d.GrantExpiresAt, now))
		}
		x.Text("reason", a.Reason)
		switch {
		case a.Kind == records.ApprovalAzure:
			x.Claude("next", records.Code("romaine-auth azure login")+" signs the Azure CLI in")
		case a.Scope != "":
			x.Claude("grant", "owner-guard lets this session's calls within it past while it lasts")
		default:
			x.Claude("grant", "owner-guard lets this session past while it lasts")
		}
		return x.String()
	case ApprovalDenied:
		x = records.NoticeHeaded(what+" denied").Text("reason", a.Reason)
	case ApprovalRevoked:
		x = records.NoticeHeaded(what+" revoked").Text("reason", a.Reason)
	case ApprovalExpired:
		x = records.NoticeHeaded(what + " request lapsed")
		if a.RequestExpiresAt > 0 {
			x.Row("lapsed at", records.ClockAt(a.RequestExpiresAt, now))
		}
		x.Text("reason", a.Reason).Row("decision", "none, it lapsed undecided")
	case ApprovalGone:
		x = records.NoticeHeaded(what+" request gone").
			Text("reason", a.Reason).
			Row("decision", "none, auth no longer has the request")
	default:
		x = records.NoticeHeaded(what+" request ended").Text("reason", a.Reason).Said("auth", d.Status)
	}
	return x.Claude("again", "strip-owner doesn't file it again").String()
}
