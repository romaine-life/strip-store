package stripstore

import (
	"path"
	"regexp"
	"strconv"
	"strings"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// HoldPost is the post at-claude's held block shows for the PR under key, "" for none;
// remote heads it as a remote wait on another session's PR (wait.go).
func (s *Store) HoldPost(key string, remote bool, hide func(records.Check) bool, now time.Time) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	r, ok := s.prs[key]
	if !ok {
		return ""
	}
	n := s.view(r)
	head := records.HoldHeading(n)
	if remote {
		head = records.RemoteHolding(n)
	}
	return records.HeadedHoldPost(head, n, r.delivery, s.ciLoad, s.usual, hide, now)
}

// holdLine is what a session waits on in one line, for a table row: the PR by its
// linked title and its phase in words, as a remote wait where remote.
func (s *Store) holdLine(key string, remote bool) (pr, waiting string, ok bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	r, ok := s.prs[key]
	if !ok {
		return "", "", false
	}
	n := s.view(r)
	head := records.HoldHeading(n)
	if remote {
		head = records.RemoteHolding(n)
	}
	return records.PRLink(n), strings.ToLower(head[:1]) + head[1:], true
}

// toolHold is a tool's hold on a PR: "pull-request ready owner/repo#1", the tool and
// its subcommand ("pull-request apply-watch owner/repo#1"), or one word.
var toolHold = regexp.MustCompile(`^(\S+(?: [a-z][-a-z]*)?) (\S+/\S+)#(\d+)$`)

// holdSentence says a tool's hold on nothing the records hold, in words, naming no tool.
func holdSentence(label string) string {
	if m := landHold.FindStringSubmatch(label); m != nil {
		if strings.HasPrefix(label, "delivering") {
			return "Waiting for " + m[1] + " #" + m[2] + " to be delivered"
		}
		return "Waiting for " + m[1] + " #" + m[2] + " to land"
	}
	if ids, ok := strings.CutPrefix(label, "wp wait "); ok {
		f := strings.Fields(ids)
		if len(f) == 1 {
			return "Waiting for " + f[0] + " to close"
		}
		return "Waiting for " + strings.Join(f[:len(f)-1], ", ") + " and " + f[len(f)-1] + " to close"
	}
	if label == "pull-request logs" {
		return "Following a CI job's log"
	}
	if m := toolHold.FindStringSubmatch(label); m != nil {
		pr := path.Base(m[2]) + " #" + m[3]
		switch m[1] {
		case "pull-request apply-watch":
			return "Waiting for " + pr + "'s apply"
		case "pull-request manual-apply":
			return "Waiting for " + pr + "'s manual apply"
		case "pull-request merge-watch":
			return "Waiting for " + pr + " to merge"
		case "pull-request watch":
			return "Waiting for " + pr + "'s checks"
		case "pull-request ready":
			return "Waiting for " + pr + " to be ready"
		}
	}
	return "Waiting on " + label
}

// heldPR is the PR a hold's label names in the records, by its key, if any: pr land's
// "landing r #1" or a tool's "pull-request ready owner/repo#1".
func (s *Store) heldPR(session, label string) (key, phase string, ok bool) {
	if m := landHold.FindStringSubmatch(label); m != nil {
		number, _ := strconv.Atoi(m[2])
		return s.PhaseOf(session, m[1], number)
	}
	if m := toolHold.FindStringSubmatch(label); m != nil {
		number, _ := strconv.Atoi(m[3])
		return s.PhaseOf(session, path.Base(m[2]), number)
	}
	return "", "", false
}
