package stripstore

import (
	"encoding/json"
	"strings"
	"testing"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// A Low peer may make the requests a session's tools make, with Notes whose repo, host
// and commits can't become a path or an option; it may not stop the owner, report the
// account's limits, or make a request no session tool makes.
func TestLowRequests(t *testing.T) {
	good := records.Note{Host: "forgejo.romaine.life", Repo: "romaine-life/agent-tools", Number: 7, Head: "0123456789abcdef0123456789abcdef01234567"}
	commit := records.Note{Host: "forgejo.romaine.life", Repo: "romaine-life/fzt-frontend", Merge: "abcdef0"}
	with := func(n records.Note, change func(*records.Note)) records.Note { change(&n); return n }
	params := func(v any) json.RawMessage {
		b, err := json.Marshal(v)
		if err != nil {
			t.Fatal(err)
		}
		return b
	}
	allowed := map[string]any{
		"note": good, "land": commit, "own": records.OwnRequest{Note: good, Session: "s"}, "give": records.GiveRequest{Note: good, From: "s", To: "t"},
		"rerun":       records.RerunRequest{Note: good, Reason: "runner died"},
		"remote-wait": records.RemoteWaitRequest{Note: good, Session: "s"}, "conversation": records.ConversationRef{ID: "claude-s", Session: "s"},
		"save": records.SaveRequest{ID: "claude-s"}, "ask": records.AskRequest{Session: "s", Text: "hi"}, "changed": nil,
		"pr": "https://forgejo.romaine.life/o/r/pulls/1", "ci": nil, "mark": records.WorkPackages,
		"wait": records.WaitRequest{Repo: "o/r"}, "hold": records.HoldRequest{Session: "s", Label: "pull-request watch"}, "check-hold": "s", "wake": "s",
	}
	for method, in := range allowed {
		if err := lowRequest(method, params(in)); err != nil {
			t.Errorf("%s: %v", method, err)
		}
	}
	refused := map[string]struct {
		in   any
		says string
	}{
		"stop":            {nil, "can't stop strip-owner"},
		"account":         {records.AccountReading{Provider: "claude"}, "at-claude's host"},
		"landing":         {good, "no tool a session runs"},
		"account-reading": {"claude", "side panel"},
		"new-one":         {nil, "isn't one of the requests"},
	}
	for method, c := range refused {
		if err := lowRequest(method, params(c.in)); err == nil || !strings.Contains(err.Error(), c.says) {
			t.Errorf("%s: %v, want it refused saying %q", method, err, c.says)
		}
	}
	bad := map[string]records.Note{
		"repo outside owner/name": with(good, func(n *records.Note) { n.Repo = "o/r/../../admin" }),
		"repo of dots":            with(good, func(n *records.Note) { n.Repo = "../r" }),
		"host with a path":        with(good, func(n *records.Note) { n.Host = "evil.example/x?" }),
		"head an option":          with(good, func(n *records.Note) { n.Head = "--upload-pack=calc" }),
		"merge an option":         with(commit, func(n *records.Note) { n.Merge = "-o" }),
		"number below 0":          with(good, func(n *records.Note) { n.Number = -1 }),
	}
	for name, n := range bad {
		for _, req := range []struct {
			method string
			in     any
		}{{"note", n}, {"land", n}, {"own", records.OwnRequest{Note: n, Session: "s"}}, {"give", records.GiveRequest{Note: n, From: "s", To: ""}},
			{"rerun", records.RerunRequest{Note: n}}, {"remote-wait", records.RemoteWaitRequest{Note: n, Session: "s"}}} {
			if err := lowRequest(req.method, params(req.in)); err == nil {
				t.Errorf("%s: %s was taken", name, req.method)
			}
		}
	}
	for method := range lowRefusals {
		if lowMethods[method] {
			t.Errorf("%s is both allowed and refused", method)
		}
	}
}
