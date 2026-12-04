package stripstore

import (
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"sync"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// Server answers Call. Changed runs after anything the strip shows changed, or when a
// caller says something outside the records did, such as a pane starting a conversation.
type Server struct {
	Store     *Store
	Changed   func()
	Listening func() bool
	Stop      func()
	// CheckHold brings a session's hold up to date as its turn ends (owner.CheckHold).
	CheckHold func(session string)
	// Handed reads a PR just handed over, so one already merged starts its delivery
	// with no event to wait for.
	Handed func(records.Note)
	// HookCame says session's pr-wake hook waits for its wakes (wakehook.go).
	HookCame func(session string)
	// Rerun runs a merged PR's failed release again, and says what it started.
	Rerun func(records.RerunRequest) (string, error)
	// RemoteWait makes a session a waiter on a PR another session owns, and says what
	// it will hear (wait.go, AGT-59).
	RemoteWait func(records.RemoteWaitRequest) (string, error)
	// Approval files a grant a session asks Nelson for and follows it to its decision, and
	// says what the session will hear (approval.go, AGT-74).
	Approval func(records.ApprovalRequest) (string, error)
	// HideCheck drops a head's check that says nothing from the held block's post, such
	// as a suite that runs only on main (pr.MainOnly).
	HideCheck func(records.Check) bool
	// Refused hears each request refused a peer below Medium integrity (lowpeer.go), for
	// strip-owner's log.
	Refused func(method string, err error)

	mu    sync.Mutex
	seqs  map[string]uint64
	holds map[uint64]liveHold
	all   uint64
	// wakeHooks is each session's waiting pr-wake hook (wakehook.go).
	wakeHooks map[string]*wakeHook

	holdSeq uint64
	moved   chan struct{}
}

func NewServer(store *Store) *Server {
	return &Server{Store: store, Changed: func() {}, Listening: func() bool { return false }, Stop: func() {}, CheckHold: func(string) {}, Handed: func(records.Note) {}, HookCame: func(string) {}, Refused: func(string, error) {},
		Rerun:      func(records.RerunRequest) (string, error) { return "", errors.New("no owner to rerun it") },
		Approval:   func(records.ApprovalRequest) (string, error) { return "", errors.New("no owner to file it") },
		RemoteWait: func(records.RemoteWaitRequest) (string, error) { return "", errors.New("no owner to wait on it") }, seqs: map[string]uint64{},
		holds: map[uint64]liveHold{}, wakeHooks: map[string]*wakeHook{}, moved: make(chan struct{})}
}

// Bump says repo has news; with repo "", anything may have changed, as after a
// reconnect, so every wait looks again.
func (s *Server) Bump(repo string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if repo == "" {
		s.all++
	} else {
		s.seqs[repo]++
	}
	close(s.moved)
	s.moved = make(chan struct{})
}

func (s *Server) seq(repo string) uint64 { return s.seqs[repo] + s.all }

func (s *Server) mark(repo string) uint64 {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.seq(repo)
}

func (s *Server) wait(w records.WaitRequest) uint64 {
	deadline := time.After(time.Duration(w.Seconds) * time.Second)
	for {
		s.mu.Lock()
		now, moved := s.seq(w.Repo), s.moved
		s.mu.Unlock()
		if now != w.Seq {
			return now
		}
		select {
		case <-moved:
		case <-deadline:
			return now
		}
	}
}

// Moved is closed by the next Bump: anything a session may have to hear changes with one.
func (s *Server) Moved() <-chan struct{} {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.moved
}

// Dispatch answers one request: Serve's, and Call's inside strip-owner (records.UseLocal).
func (s *Server) Dispatch(method string, params json.RawMessage) (any, error) {
	switch method {
	case "note":
		var n records.Note
		if err := json.Unmarshal(params, &n); err != nil {
			return nil, err
		}
		changed, err := s.Store.Note(n)
		if changed {
			s.Changed()
			s.Bump(n.Repo)
		}
		return nil, err
	case "land":
		var n records.Note
		if err := json.Unmarshal(params, &n); err != nil {
			return nil, err
		}
		if err := s.Store.Hand(n); err != nil {
			return nil, err
		}
		s.Handed(n)
		return s.Listening(), nil
	case "own":
		var o records.OwnRequest
		if err := json.Unmarshal(params, &o); err != nil {
			return nil, err
		}
		return nil, s.Store.Own(o.Note, o.Session)
	case "give":
		var g records.GiveRequest
		if err := json.Unmarshal(params, &g); err != nil {
			return nil, err
		}
		if err := s.Store.Give(g.Note, g.From, g.To); err != nil {
			return nil, err
		}
		s.Changed()
		s.Bump(g.Note.Repo)
		return nil, nil
	case "rerun":
		var r records.RerunRequest
		if err := json.Unmarshal(params, &r); err != nil {
			return nil, err
		}
		return s.Rerun(r)
	case "remote-wait":
		var r records.RemoteWaitRequest
		if err := json.Unmarshal(params, &r); err != nil {
			return nil, err
		}
		return s.RemoteWait(r)
	case "continue":
		var r records.ContinueRequest
		if err := json.Unmarshal(params, &r); err != nil {
			return nil, err
		}
		if r.Session == "" {
			return nil, errors.New("continuing is a session's: run it in a Claude or Codex conversation")
		}
		return s.Store.Continue(r.Session, r.Note)
	case "approval":
		var r records.ApprovalRequest
		if err := json.Unmarshal(params, &r); err != nil {
			return nil, err
		}
		if err := r.Check(); err != nil {
			return nil, err
		}
		return s.Approval(r)
	case "landing":
		var n records.Note
		if err := json.Unmarshal(params, &n); err != nil {
			return nil, err
		}
		return s.Store.Landing(n), nil
	case "ask":
		var a records.AskRequest
		if err := json.Unmarshal(params, &a); err != nil {
			return nil, err
		}
		if err := s.Store.Ask(a.Session, a.Text); err != nil {
			return nil, err
		}
		s.Bump("")
		return nil, nil
	case "conversation":
		var c records.ConversationRef
		if err := json.Unmarshal(params, &c); err != nil {
			return nil, err
		}
		return s.Store.Conversation(c.ID, c.Session), nil
	case "pr":
		var url string
		if err := json.Unmarshal(params, &url); err != nil {
			return nil, err
		}
		if n, ok := s.Store.PR(url); ok {
			return &n, nil
		}
		return nil, nil
	case "save":
		var r records.SaveRequest
		if err := json.Unmarshal(params, &r); err != nil {
			return nil, err
		}
		saved, err := s.Store.Save(r.ID, r.Version, r.State)
		if saved {
			s.Changed()
		}
		return saved, err
	case "changed":
		s.Changed()
		return nil, nil
	case "mark":
		var repo string
		if err := json.Unmarshal(params, &repo); err != nil {
			return nil, err
		}
		return records.Mark{Seq: s.mark(repo), Listening: s.Listening()}, nil
	case "wait":
		var w records.WaitRequest
		if err := json.Unmarshal(params, &w); err != nil {
			return nil, err
		}
		return s.wait(w), nil
	case "stop":
		s.Stop()
		return nil, nil
	case "account":
		var r records.AccountReading
		if err := json.Unmarshal(params, &r); err != nil {
			return nil, err
		}
		kept, err := s.Store.SetAccount(r)
		if kept {
			s.Changed()
		}
		return nil, err
	case "account-reading":
		// The newest reading of a provider's limits, whole, for the side panel's usage
		// view (ATC-252); nil with none held.
		var provider string
		if err := json.Unmarshal(params, &provider); err != nil {
			return nil, err
		}
		if r, ok := s.Store.Account(provider); ok {
			return &r, nil
		}
		return nil, nil
	case "ci":
		if l, ok := s.Store.CILoad(); ok {
			return &l, nil
		}
		return nil, nil
	case "check-hold":
		var session string
		if err := json.Unmarshal(params, &session); err != nil {
			return nil, err
		}
		s.CheckHold(session)
		return nil, nil
	}
	return nil, fmt.Errorf("no method %q", method)
}

// Serve answers one request per connection until the listener closes.
func (s *Server) Serve(l net.Listener) error {
	for {
		conn, err := l.Accept()
		if err != nil {
			if errors.Is(err, net.ErrClosed) {
				return nil
			}
			return err
		}
		go s.answer(conn, time.Now())
	}
}

// answer answers conn's one request. A peer below Medium integrity, a Claude session's
// tools on Windows, may make only the requests lowpeer.go lists.
func (s *Server) answer(conn net.Conn, accepted time.Time) {
	defer conn.Close()
	level := peerLevel(conn, accepted)
	var req records.Request
	if err := json.NewDecoder(conn).Decode(&req); err != nil {
		return
	}
	if level < records.LevelMedium {
		if err := lowRequest(req.Method, req.Params); err != nil {
			s.Refused(req.Method, err)
			json.NewEncoder(conn).Encode(records.Response{Error: err.Error()})
			return
		}
	}
	switch req.Method {
	case "hold":
		s.answerHold(conn, req.Params)
		return
	case "wake":
		s.answerWake(conn, req.Params)
		return
	}
	var resp records.Response
	result, err := s.Dispatch(req.Method, req.Params)
	if err == nil {
		resp.Result, err = json.Marshal(result)
	}
	if err != nil {
		resp.Error = err.Error()
	}
	json.NewEncoder(conn).Encode(resp)
}
