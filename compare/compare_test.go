// The Rust crate side by side with the Go package (ATT-102). TestCompareStore writes a
// sequence of operations and runs it on a Go store, recording each answer and the store's
// final state; the Rust's compare test (rust/tests/compare.rs) runs the same operations on
// a Rust store, compares every answer, and reads the Go's database. TestCompareRead, run
// with CMP_READ naming the Rust's database, reads it with the Go store and records what it
// finds, for the Rust to compare. Skipped unless CMP_DIR is set; README.md says how.
package compare

import (
	"encoding/json"
	"fmt"
	mrand "math/rand/v2"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"testing"
	"time"

	records "forgejo.romaine.life/romaine-life/strip-protocol"
	stripstore "forgejo.romaine.life/romaine-life/strip-store"
)

// Op is one operation on the store.
type Op struct {
	Op      string              `json:"op"`
	Note    records.Note        `json:"note"`
	Session string              `json:"session"`
	To      string              `json:"to"`
	Text    string              `json:"text"`
	Head    string              `json:"head"`
	N       int64               `json:"n"`
	D       records.Delivery    `json:"d"`
	Timings []records.Timing    `json:"timings"`
	Load    records.CILoad      `json:"load"`
	Run     records.RunEvent    `json:"run"`
	A       stripstore.Approval `json:"a"`
	Dec     stripstore.Decision `json:"dec"`
}

var r = mrand.New(mrand.NewPCG(102, 52))

func pick[T any](xs ...T) T { return xs[r.IntN(len(xs))] }

var sessions = []string{"s1", "s2", "s3"}

// The PRs, each owned by the session of the same index, so the Go's map order never decides
// which of two a session hears first.
func notes(i int) records.Note {
	repo := []string{"o/r", "o/tool", "o/home"}[i]
	return records.Note{Host: "h", Repo: repo, Number: i + 1, Title: fmt.Sprintf("PR %d [x]", i+1), URL: fmt.Sprintf("https://h/%s/pulls/%d", repo, i+1)}
}

var base int64 = 1_780_000_000

func genOps(n int) []Op {
	var ops []Op
	at := base
	prs := []records.Note{notes(0), notes(1), notes(2)}
	for range n {
		at += 1 + r.Int64N(300)
		i := r.IntN(3)
		p := prs[i]
		owner := sessions[i]
		note := p
		note.Updated = at
		note.State = pick("open", "CI running", "CI failed", "merged", "closed", "awaiting")
		note.Detail = pick("", "d", "2 check(s) pending · 3 behind")
		if r.IntN(2) == 0 {
			note.Head = pick("aaaaaaa", "bbbbbbb")
			note.Opened = base
			if note.State == "merged" {
				note.Merged = at
			}
			for k := r.IntN(4); k > 0; k-- {
				note.Checks = append(note.Checks, records.Check{Name: pick("ci / a", "ci / b", "ci / c"), State: pick(records.CheckPassed, records.CheckRunning, records.CheckFailed), Took: r.Int64N(600), Started: pick[int64](0, at-100)})
			}
			note.CIStarted, note.CIFinished = pick[int64](0, at-500), pick[int64](0, at-10)
			note.Release, note.ReleaseStarted, note.Released = pick("", records.CheckPassed, records.CheckRunning), pick[int64](0, at-200), pick[int64](0, at-1)
			note.Queue = pick("", "2nd in line, behind #41: its title")
		}
		session := pick(append(sessions, "")...)
		note.Session, note.Pane = session, pick("%1", "%2")
		op := Op{Note: note, Session: owner}
		switch k := r.IntN(100); {
		case k < 35:
			op.Op = "note"
		case k < 45:
			op.Op, op.Note.Session = "hand", owner
		case k < 50:
			op.Op = "own"
		case k < 58:
			op.Op, op.Text, op.Head = "trouble", pick("", "**Release failed**\n\nboom", "CI failed on "+note.Head), pick("aaaaaaa", "bbbbbbb")
		case k < 62:
			op.Op, op.Head = "moot", pick("aaaaaaa", "bbbbbbb", "ccccccc")
		case k < 70:
			op.Op, op.Text = "deliver", pick("", "", "stuck")
			op.D = records.Delivery{Done: r.IntN(3) == 0, Ticket: pick("", "https://op/wp/ATT-1"), Targets: []records.Target{{Repo: p.Repo, Tag: pick("", "v1"), Released: r.IntN(2) == 0, Deployed: r.IntN(2) == 0, Tool: pick("", "tool"), Done: r.IntN(2) == 0, Steps: []records.StepDone{{Stage: records.StageRelease, At: at - 50, Took: 40}}}}}
		case k < 74:
			op.Op, op.N, op.Text = "save", r.Int64N(3), fmt.Sprintf(`{"v":%d}`, r.IntN(9))
			op.Session = pick(sessions...)
		case k < 76:
			op.Op = "stale"
		case k < 80:
			op.Op = "timings"
			for j := r.IntN(3); j >= 0; j-- {
				op.Timings = append(op.Timings, records.Timing{Repo: p.Repo, Name: pick("", records.StageCI, "ci / a"), Source: pick("x", "y", "z", "w"), Seconds: r.Int64N(900), At: at - r.Int64N(1000)})
			}
		case k < 82:
			op.Op, op.Text = "ask", pick("hello", "look again")
			op.Session = pick(sessions...)
		case k < 84:
			op.Op = "take"
			op.Session = pick(sessions...)
		case k < 87:
			// Each session waits on the PR after its own, so it never waits on two.
			op.Op, op.Session = "wait", sessions[(i+2)%3]
		case k < 89:
			op.Op = "follow"
		case k < 90:
			op.Op, op.Session, op.Note = "continue", pick(sessions...), prs[r.IntN(len(prs))]
		case k < 91:
			op.Op, op.Session = "approval", pick(sessions...)
			op.A = stripstore.Approval{Kind: pick(records.ApprovalBreakGlass, records.ApprovalAzure, "continue"), ID: fmt.Sprint(at), ApproveURL: "https://auth/a", RequestExpiresAt: at + 600, Reason: "why", Minutes: pick(0, 30)}
			if op.A.Kind == records.ApprovalBreakGlass {
				op.A.Scope = pick("", "ssh upstairspc", "gh romaine-life/*")
			}
			op.N = at
		case k < 93:
			op.Op, op.Dec = "decide", stripstore.Decision{Status: pick("approved", "denied", "expired", "gone", "revoked", "pending"), DecidedBy: pick("", "nelson"), GrantExpiresAt: pick[int64](0, at+900)}
		case k < 95:
			op.Op = "run"
			op.Run = records.RunEvent{ID: r.Int64N(50), Number: r.IntN(5), Workflow: pick("ci.yml", "release.yml"), Event: "push", Status: pick("waiting", "running", "success", "failure", "skipped", "blocked")}
			op.Head, op.N = pick("", "aaaaaaa"), at
		case k < 97:
			op.Op = "ciload"
			op.Load = records.CILoad{Observed: at, Jobs: []records.CIJob{{ID: 1, Repo: p.Repo, Name: "a", Status: "waiting", URL: "/o/r/actions/runs/1/jobs/0", Seen: at - 30}}}
		default:
			op.Op, op.Text, op.N = "cursor", pick("pr-events", "activity"), at
		}
		ops = append(ops, op)
	}
	return ops
}

func js(v any) string {
	b, err := json.Marshal(v)
	if err != nil {
		return "error: " + err.Error()
	}
	return string(b)
}

func errText(err error) string {
	if err == nil {
		return ""
	}
	return err.Error()
}

// pending is the approvals filed so far, the latest last, for decide to name.
var pending []stripstore.Approval

func apply(s *stripstore.Store, op Op) []string {
	switch op.Op {
	case "note":
		c, err := s.Note(op.Note)
		return []string{fmt.Sprint(c), errText(err)}
	case "hand":
		return []string{errText(s.Hand(op.Note))}
	case "own":
		return []string{errText(s.Own(op.Note, op.Session))}
	case "trouble":
		news, err := s.Trouble(op.Note, op.Text, op.Head)
		return []string{fmt.Sprint(news), errText(err)}
	case "moot":
		m, err := s.Moot(op.Note, op.Head)
		return []string{fmt.Sprint(m), errText(err)}
	case "deliver":
		news, err := s.Deliver(op.Note, op.D, op.Text)
		return []string{fmt.Sprint(news), errText(err)}
	case "save":
		ok, err := s.Save("c-"+op.Session, op.N, []byte(op.Text))
		return []string{fmt.Sprint(ok), errText(err)}
	case "stale":
		return []string{errText(s.SetStale(op.Note, op.Note.State != "merged"))}
	case "timings":
		return []string{errText(s.AddTimings(op.Timings))}
	case "ask":
		return []string{errText(s.Ask(op.Session, op.Text))}
	case "take":
		t, ok, err := s.Next(op.Session)
		if !ok || err != nil {
			return []string{fmt.Sprint(ok), errText(err)}
		}
		told, err := s.Told(t)
		return []string{"true", t.Text, t.Key(), fmt.Sprint(told), errText(err)}
	case "wait":
		return []string{errText(s.Wait(op.Note, op.Session))}
	case "follow":
		d, err := s.FollowWaited(op.Note)
		return []string{fmt.Sprint(d), errText(err)}
	case "approval":
		err := s.AddApproval(op.Session, op.A, op.N)
		if err == nil {
			pending = append(pending, op.A)
		}
		return []string{errText(err)}
	case "continue":
		said, err := s.Continue(op.Session, op.Note)
		return []string{said, errText(err)}
	case "decide":
		if len(pending) == 0 {
			return []string{"none"}
		}
		a := pending[len(pending)-1]
		news, err := s.Decide(a, op.Dec)
		return []string{fmt.Sprint(news), errText(err)}
	case "run":
		run, err := s.PutRun(op.Note.Repo, op.Head, op.Run, op.N)
		return []string{js(run), errText(err)}
	case "ciload":
		return []string{errText(s.SetCILoad(op.Load))}
	case "cursor":
		if op.N%3 == 0 {
			return []string{errText(s.DropCursor(op.Text))}
		}
		return []string{errText(s.SetCursor(op.Text, stripstore.Cursor{ID: fmt.Sprint(op.N), Time: op.N}))}
	}
	return []string{"no op " + op.Op}
}

// view is what the store shows of itself, each list in an order that doesn't hang on the
// Go's map order.
func view(s *stripstore.Store) []string {
	var out []string
	now := time.Unix(base+86400, 0)
	for i, session := range sessions {
		c := s.Conversation("c-"+session, session)
		sort.SliceStable(c.PRs, func(i, j int) bool {
			if c.PRs[i].Updated != c.PRs[j].Updated {
				return c.PRs[i].Updated > c.PRs[j].Updated
			}
			return c.PRs[i].Key() < c.PRs[j].Key()
		})
		out = append(out, js(c), s.Waiting(session), js(s.Problems(session)), s.WindowApproval(session), fmt.Sprint(s.Continues(notes(i))))
		phases := s.WaitingPhases(session)
		var keys []string
		for k, v := range phases {
			keys = append(keys, k+"="+v)
		}
		sort.Strings(keys)
		out = append(out, strings.Join(keys, ","))
		for i := range 3 {
			n := notes(i)
			for _, repo := range []string{"o/r", "o/tool", "o/home"} {
				n.Repo, n.URL = repo, fmt.Sprintf("https://h/%s/pulls/%d", repo, i+1)
				if !s.Landing(n) && s.Owner(n) == "" && !s.IsDelivering(n) && s.Problem(n) == "" {
					continue
				}
				who, post := s.ShowFor(n)
				out = append(out, n.Key(), fmt.Sprint(s.Landing(n)), s.Owner(n), fmt.Sprint(s.IsDelivering(n)), s.Problem(n), fmt.Sprint(s.Front(n)),
					s.AlertFor(n), who, post, fmt.Sprint(s.Quiet(n.Key())), fmt.Sprint(s.RemoteOver(n, session)), s.HoldPost(n.Key(), false, nil, now))
			}
		}
	}
	var open []string
	for _, o := range s.Unfinished() {
		sort.Strings(o.Sessions)
		open = append(open, js(o))
	}
	sort.Strings(open)
	var flying []string
	for _, n := range s.InFlight() {
		flying = append(flying, n.Key())
	}
	sort.Strings(flying)
	var delivering []string
	for _, d := range s.Delivering() {
		delivering = append(delivering, d.Key()+" "+js(d.Delivery))
	}
	sort.Strings(delivering)
	tickets, err := s.TicketRecords()
	out = append(out, strings.Join(open, "\n"), strings.Join(flying, ","), strings.Join(delivering, "\n"), js(tickets), errText(err), js(s.PendingApprovals()))
	for _, repo := range []string{"o/r", "o/tool", "o/home"} {
		runs, complete := s.RunsOn(repo, "aaaaaaa", 0)
		of, ofComplete := s.RunsOf(repo, "ci.yml", 0)
		out = append(out, js(runs), fmt.Sprint(complete), js(of), fmt.Sprint(ofComplete), fmt.Sprint(s.Timed(repo)),
			fmt.Sprint(s.Usual(repo, ""), " ", s.Usual(repo, records.StageCI), " ", s.Usual(repo, "ci / a")))
	}
	for _, topic := range []string{"pr-events", "activity"} {
		c, ok := s.Cursor(topic)
		out = append(out, js(c), fmt.Sprint(ok))
	}
	l, ok := s.CILoad()
	out = append(out, js(l), fmt.Sprint(ok))
	states := s.States()
	var ids []string
	for id, st := range states {
		ids = append(ids, id+"="+string(st))
	}
	sort.Strings(ids)
	out = append(out, strings.Join(ids, ","))
	return out
}

func TestCompareStore(t *testing.T) {
	dir := os.Getenv("CMP_DIR")
	if dir == "" || os.Getenv("CMP_READ") != "" {
		t.Skip("CMP_DIR names where the cases go")
	}
	ops := genOps(4000)
	path := filepath.Join(dir, "go.db")
	os.Remove(path)
	s, err := stripstore.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	var answers [][]string
	for i, op := range ops {
		a := apply(s, op)
		if i%100 == 99 {
			a = append(a, view(s)...)
		}
		answers = append(answers, a)
	}
	final := view(s)
	s.Close()
	// What a store opened on it finds: the history keeps only its columns, so a reopened
	// store, not a live one, is what the Rust's reading compares with.
	again, err := stripstore.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	write(t, filepath.Join(dir, "go-reopened.json"), view(again))
	again.Close()
	write(t, filepath.Join(dir, "ops.json"), ops)
	write(t, filepath.Join(dir, "go-answers.json"), answers)
	write(t, filepath.Join(dir, "go-final.json"), final)
	t.Logf("%d operations run", len(ops))
}

// TestCompareRead reads the database CMP_READ names with the Go store, as it is, and writes
// its view, for the Rust to compare with its own of the same file.
func TestCompareRead(t *testing.T) {
	dir, path := os.Getenv("CMP_DIR"), os.Getenv("CMP_READ")
	if dir == "" || path == "" {
		t.Skip("CMP_READ names the database to read")
	}
	s, err := stripstore.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	v := view(s)
	// A write the other side's next open must see.
	if _, err := s.Save("c-go", 0, []byte(`{"from":"go"}`)); err != nil {
		t.Fatal(err)
	}
	s.Close()
	write(t, filepath.Join(dir, "go-reads-"+filepath.Base(path)+".json"), v)
}

func write(t *testing.T, path string, v any) {
	t.Helper()
	b, err := json.Marshal(v)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, b, 0o600); err != nil {
		t.Fatal(err)
	}
}
