package stripstore

import (
	"encoding/json"
	"fmt"
	"io"
	"maps"
	"net"
	"regexp"
	"slices"
	"strings"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

type liveHold struct {
	session, label string
}

// Hold records a live hold and returns what lets it go: answerHold's, and records.Hold's
// inside strip-owner (records.UseLocal).
func (s *Server) Hold(h records.HoldRequest) (release func()) {
	s.mu.Lock()
	s.holdSeq++
	id := s.holdSeq
	s.holds[id] = liveHold{h.Session, h.Label}
	s.mu.Unlock()
	s.Changed()
	return func() {
		s.mu.Lock()
		delete(s.holds, id)
		s.mu.Unlock()
		s.Changed()
	}
}

// Held is the label of a live hold session has, "" for none.
func (s *Server) Held(session string) string {
	s.mu.Lock()
	defer s.mu.Unlock()
	var newest uint64
	label := ""
	for id, h := range s.holds {
		if h.session == session && id > newest {
			newest, label = id, h.label
		}
	}
	return label
}

// Waiting is what session waits on: a live hold, else a PR on its way.
func (s *Server) Waiting(session string) string {
	if label := s.Held(session); label != "" {
		return label
	}
	return s.Store.Waiting(session)
}

// landHold is pr land's and github land's label for a PR it hands over: "landing r #1",
// or "delivering r #1" for one already merged.
var landHold = regexp.MustCompile(`^(?:landing|delivering) (\S+) #(\d+)$`)

// WaitingOn is what at-claude's held block shows while strip-owner holds session
// (AGT-48, ATC-183), "" for nothing: one PR it waits on as that PR's post (holdPost),
// one tool's hold on no PR the records hold as a sentence, and more than one thing as a
// table of each. A hold that names a PR the records hold (pr land's "landing r #1", a
// tool's "pull-request ready owner/repo#1") is that PR, not a second thing. A PR waited on from
// outside is headed as a remote wait (AGT-59). A grant the session asked Nelson for is its
// request's post (approval.go, AGT-74). Waiting stays as it
// is: @claude-hold is read by tmux's status, the Stop hook, Codex and at-claude's nav.
func (s *Server) WaitingOn(session string, now time.Time) string {
	prs := map[string]bool{}
	for key := range s.Store.WaitingPhases(session) {
		prs[key] = true
	}
	remote := s.Store.RemoteWaits(session)
	var sentences []string
	for _, label := range s.heldLabels(session) {
		if key, _, ok := s.Store.heldPR(session, label); ok {
			prs[key] = true
			continue
		}
		if sentence := holdSentence(label); !slices.Contains(sentences, sentence) {
			sentences = append(sentences, sentence)
		}
	}
	posts, approvals := s.Store.approvalPosts(session, now)
	switch {
	case len(posts) == 1 && len(prs) == 0 && len(sentences) == 0:
		return posts[0]
	case len(prs) == 1 && len(sentences) == 0 && len(posts) == 0:
		for key := range prs {
			return s.Store.HoldPost(key, remote[key], s.HideCheck, now)
		}
	case len(prs) == 0 && len(sentences) == 1 && len(posts) == 0:
		return sentences[0]
	case len(prs) == 0 && len(sentences) == 0 && len(posts) == 0:
		return ""
	}
	var b strings.Builder
	fmt.Fprintf(&b, "**Waiting on %d things**\n\n| | |\n|---|---|\n", len(prs)+len(sentences)+len(posts))
	for _, row := range approvals {
		b.WriteString(row + "\n")
	}
	for _, key := range slices.Sorted(maps.Keys(prs)) {
		if pr, waiting, ok := s.Store.holdLine(key, remote[key]); ok {
			b.WriteString("| " + pr + " | " + waiting + " |\n")
		}
	}
	slices.Sort(sentences)
	for _, sentence := range sentences {
		b.WriteString("| " + records.TableCell.Replace(sentence) + " | |\n")
	}
	return strings.TrimRight(b.String(), "\n")
}

// heldLabels is the label of each live hold session has.
func (s *Server) heldLabels(session string) []string {
	s.mu.Lock()
	defer s.mu.Unlock()
	var labels []string
	for _, h := range s.holds {
		if h.session == session {
			labels = append(labels, h.label)
		}
	}
	return labels
}

// answerHold keeps the hold for as long as the caller keeps the connection.
func (s *Server) answerHold(conn net.Conn, params json.RawMessage) {
	var h records.HoldRequest
	if err := json.Unmarshal(params, &h); err != nil || h.Session == "" || h.Label == "" {
		json.NewEncoder(conn).Encode(records.Response{Error: "a hold needs a session and a label"})
		return
	}
	release := s.Hold(h)
	defer release()
	if json.NewEncoder(conn).Encode(records.Response{Result: json.RawMessage("true")}) != nil {
		return
	}
	io.Copy(io.Discard, conn)
}
