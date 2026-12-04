package stripstore

import (
	"encoding/json"
	"fmt"
	"regexp"
	"strings"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// lowMethods are the requests a peer below Medium may make: those the tools a session
// runs send, and nothing that has the owner run a program or write a path the caller
// picks. A method added to the server is Medium's alone until it is listed here.
var lowMethods = map[string]bool{
	// pull-request status, pull-request watch, pull-request ready, pull-request create and menu-save record a PR's or commit's
	// state (pr.Note, pr/commit.go) and hand it over to be landed and delivered
	// (pr/land.go, pr/github_land.go); the session that read it takes it (own) and gives
	// it on (strip-owner give). The owner lands it with its own forge clients; the Notes
	// are checked first (lowNote).
	"note": true, "land": true, "own": true, "give": true,
	// strip-owner rerun and wait: a failed release or CI run again on its forge, and a
	// wait on another session's PR.
	"rerun": true, "remote-wait": true,
	// strip-owner continue: the session's own choice to be woken once its PRs land, which
	// changes nothing but that.
	"continue": true,
	// strip-owner approval: a grant filed with romaine-auth, a program the owner names, with
	// the kind, reason and minutes checked first (ApprovalRequest.Check) and passed as one
	// argument each, so none becomes an option.
	"approval": true,
	// The strip's own records of the conversation, which every tmux-strip hook and
	// command reads and writes (strip.Store), the person's message (tmux-strip ask), and
	// a nudge to redraw (claude-pane, pr.Changed).
	"conversation": true, "save": true, "ask": true, "changed": true,
	// Reads and waits: a PR the panel shows, the CI load, and the events wp wait and a
	// Forgejo pull-request watch wait on.
	"pr": true, "ci": true, "mark": true, "wait": true,
	// The window held while a tool waits (records.Hold), the Stop hook's look at the
	// hold (claude-pane), and the pr-wake hook's wait for a wake (tmux-strip pr-wake).
	"hold": true, "check-hold": true, "wake": true,
}

// lowRefusals say why a Low peer can't make a request the server has.
var lowRefusals = map[string]string{
	"stop":    "a session can't stop strip-owner, since nothing it runs can start it again",
	"account": "the account's limits come from at-claude's host, as each turn ends, not from a session",
	"landing": "no tool a session runs asks it",
	// The account's email and limits are the side panel's to show, which the person's
	// window opens; no tool a session runs reads them (ATC-252).
	"account-reading": "the account's reading is read by the side panel, not a session's tools",
}

// lowRequest says why the owner refuses a Low peer's request, or nil when it may make it.
// A request that doesn't read is left for dispatch to refuse.
func lowRequest(method string, params json.RawMessage) error {
	if !lowMethods[method] {
		why, ok := lowRefusals[method]
		if !ok {
			why = "it isn't one of the requests a session's tools make (records/lowpeer.go)"
		}
		return fmt.Errorf("strip-owner doesn't take %q from a process at Low integrity, as a Claude session's tools run: %s", method, why)
	}
	var notes []records.Note
	switch method {
	case "note", "land":
		var n records.Note
		if json.Unmarshal(params, &n) != nil {
			return nil
		}
		notes = append(notes, n)
	case "own":
		var o records.OwnRequest
		if json.Unmarshal(params, &o) != nil {
			return nil
		}
		notes = append(notes, o.Note)
	case "give":
		var g records.GiveRequest
		if json.Unmarshal(params, &g) != nil {
			return nil
		}
		notes = append(notes, g.Note)
	case "rerun":
		var r records.RerunRequest
		if json.Unmarshal(params, &r) != nil {
			return nil
		}
		notes = append(notes, r.Note)
	case "remote-wait":
		var r records.RemoteWaitRequest
		if json.Unmarshal(params, &r) != nil {
			return nil
		}
		notes = append(notes, r.Note)
	}
	for _, n := range notes {
		if err := lowNote(n); err != nil {
			return fmt.Errorf("strip-owner doesn't take %s's %q from a process at Low integrity: %w", n.Key(), method, err)
		}
	}
	return nil
}

var (
	repoName = regexp.MustCompile(`^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$`)
	hostName = regexp.MustCompile(`^[A-Za-z0-9.-]+(:[0-9]+)?$`)
	commitID = regexp.MustCompile(`^[0-9a-fA-F]{7,64}$`)
)

// lowNote checks the parts of a Low peer's Note the owner puts into a forge's API paths
// and into the commands it runs (worktree landed, git): a repo is owner/name, a host a
// host, and a head or merge commit an id, so none can become a path or an option.
func lowNote(n records.Note) error {
	switch {
	case !repoName.MatchString(n.Repo) || strings.Contains("/"+n.Repo+"/", "/./") || strings.Contains("/"+n.Repo+"/", "/../"):
		return fmt.Errorf("the repo %q isn't owner/name", n.Repo)
	case n.Host != "" && !hostName.MatchString(n.Host):
		return fmt.Errorf("the host %q isn't a host name", n.Host)
	case n.Number < 0:
		return fmt.Errorf("the PR number %d is below 0", n.Number)
	case n.Head != "" && !commitID.MatchString(n.Head):
		return fmt.Errorf("the head %q isn't a commit id", n.Head)
	case n.Merge != "" && !commitID.MatchString(n.Merge):
		return fmt.Errorf("the merge commit %q isn't a commit id", n.Merge)
	}
	return nil
}
