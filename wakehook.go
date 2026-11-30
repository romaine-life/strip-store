package stripstore

import (
	"encoding/json"
	"errors"
	"io"
	"net"
	"sync"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// A Claude with no at-claude window around it (a plain `claude` in a tmux pane, as on a
// work Mac) hears its wakes through its Stop hook, `tmux-strip pr-wake`, which Claude
// Code starts in the background as each turn ends (asyncRewake). The hook holds a
// connection here (WaitWake) until strip-owner hands it the session's next wake
// (WakeHook), then exits 2 with it, which Claude Code sends Claude as the hook's
// message. A session's newest hook takes over from an older one, which ends with
// nothing; a hook that is killed takes nothing with it.

// wakeHook is one pr-wake hook waiting on its connection.
type wakeHook struct {
	conn net.Conn
	once sync.Once
	done chan struct{} // closed once the hook is answered or gone
}

// answer hands the hook text, and says whether it went.
func (h *wakeHook) answer(text string) error {
	err := errors.New("its pr-wake hook has gone")
	h.once.Do(func() {
		result, _ := json.Marshal(text)
		h.conn.SetWriteDeadline(time.Now().Add(records.CallTimeout))
		err = json.NewEncoder(h.conn).Encode(records.Response{Result: result})
		close(h.done)
	})
	return err
}

func (h *wakeHook) gone() { h.once.Do(func() { close(h.done) }) }

// answerWake keeps a pr-wake hook's connection until it is answered or goes.
func (s *Server) answerWake(conn net.Conn, params json.RawMessage) {
	var session string
	if err := json.Unmarshal(params, &session); err != nil || session == "" {
		json.NewEncoder(conn).Encode(records.Response{Error: "a wake needs a session"})
		return
	}
	h := &wakeHook{conn: conn, done: make(chan struct{})}
	s.mu.Lock()
	older := s.wakeHooks[session]
	s.wakeHooks[session] = h
	s.mu.Unlock()
	if older != nil {
		older.answer("")
	}
	go func() {
		io.Copy(io.Discard, conn)
		h.gone()
	}()
	s.HookCame(session)
	<-h.done
	s.mu.Lock()
	if s.wakeHooks[session] == h {
		delete(s.wakeHooks, session)
	}
	s.mu.Unlock()
}

// WakeHook hands text to session's waiting pr-wake hook: nil once it went, else why not.
func (s *Server) WakeHook(session, text string) error {
	s.mu.Lock()
	h := s.wakeHooks[session]
	s.mu.Unlock()
	if h == nil {
		return errors.New("no pr-wake hook waits for it: its turn hasn't ended")
	}
	return h.answer(text)
}
