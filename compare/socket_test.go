// The socket round trip (ATT-102): the same requests from a Go and a Rust client to a Go
// and a Rust server, each server on a fresh store and a socket of its own. TestSocketCalls
// writes the requests; TestSocketServe serves until a client stops it, recording what the
// server itself sees of holds and wakes; TestSocketClient sends the requests and records
// every answer. The Rust's compare_socket test (rust/tests/compare_socket.rs) runs the four
// pairings and compares them. Each runs only when CMP_SOCKET names it; README.md says how.
package compare

import (
	"encoding/json"
	"fmt"
	mrand "math/rand/v2"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	records "forgejo.romaine.life/romaine-life/strip-protocol"
	stripstore "forgejo.romaine.life/romaine-life/strip-store"
)

// Call is one request over the socket.
type Call struct {
	Method string          `json:"method"`
	Params json.RawMessage `json:"params"`
}

func raw(t *testing.T, v any) json.RawMessage {
	b, err := json.Marshal(v)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

// genCalls is n requests a strip-owner answers, every method but hold, wake and stop
// (the script's end has those), with some params of the wrong shape.
func genCalls(t *testing.T, n int) []Call {
	r := mrand.New(mrand.NewPCG(102, 7))
	pick := func(xs ...string) string { return xs[r.IntN(len(xs))] }
	at := base
	var calls []Call
	for range n {
		at += 1 + r.Int64N(300)
		i := r.IntN(3)
		note := notes(i)
		note.Updated = at
		note.State = pick("open", "CI running", "CI failed", "merged", "closed", "awaiting")
		note.Session, note.Pane = pick(append(sessions, "")...), pick("%1", "%2")
		if r.IntN(2) == 0 {
			note.Head, note.Opened = pick("aaaaaaa", "bbbbbbb"), base
			note.Checks = []records.Check{{Name: "ci / a", State: pick(records.CheckPassed, records.CheckRunning), Took: r.Int64N(600)}}
			note.Queue = pick("", "2nd in line, behind #41: its title")
		}
		session := pick(sessions...)
		var c Call
		switch k := r.IntN(100); {
		case k < 25:
			c = Call{"note", raw(t, note)}
		case k < 32:
			note.Session = sessions[i]
			c = Call{"land", raw(t, note)}
		case k < 36:
			c = Call{"own", raw(t, records.OwnRequest{Note: note, Session: session})}
		case k < 40:
			c = Call{"give", raw(t, records.GiveRequest{Note: note, From: sessions[i], To: pick(append(sessions, "")...)})}
		case k < 44:
			c = Call{"landing", raw(t, note)}
		case k < 48:
			c = Call{"ask", raw(t, records.AskRequest{Session: session, Text: pick("hi", "look again")})}
		case k < 58:
			c = Call{"conversation", raw(t, records.ConversationRef{ID: "claude-" + session, Session: session})}
		case k < 63:
			c = Call{"pr", raw(t, note.URL)}
		case k < 67:
			c = Call{"save", raw(t, records.SaveRequest{ID: "claude-" + session, Version: r.Int64N(3), State: []byte(fmt.Sprintf(`{"v":%d}`, r.IntN(9)))})}
		case k < 69:
			c = Call{"changed", raw(t, nil)}
		case k < 72:
			c = Call{"mark", raw(t, pick(note.Repo, records.WorkPackages, ""))}
		case k < 75:
			c = Call{"wait", raw(t, records.WaitRequest{Repo: note.Repo, Seq: uint64(r.IntN(4))})}
		case k < 78:
			c = Call{"account", raw(t, records.AccountReading{Provider: pick("claude", "codex"), Observed: at - r.Int64N(900), Reading: json.RawMessage(fmt.Sprintf(`{"five_hour":%d}`, r.IntN(100)))})}
		case k < 80:
			c = Call{"account-reading", raw(t, pick("claude", "codex", "none"))}
		case k < 82:
			c = Call{"ci", raw(t, nil)}
		case k < 85:
			c = Call{"check-hold", raw(t, session)}
		case k < 87:
			c = Call{"rerun", raw(t, records.RerunRequest{Note: note, Reason: "runner died"})}
		case k < 89:
			c = Call{"remote-wait", raw(t, records.RemoteWaitRequest{Note: note, Session: session})}
		case k < 91:
			c = Call{"approval", raw(t, records.ApprovalRequest{Session: session, Kind: pick(records.ApprovalBreakGlass, records.ApprovalAzure, "continue", "nonsense"), Reason: pick("why", ""), Minutes: int(r.IntN(2) * 30)})}
		case k < 92:
			c = Call{"continue", raw(t, records.ContinueRequest{Note: note, Session: pick(session, "")})}
		case k < 94:
			c = Call{"nonsense", raw(t, nil)}
		default:
			// Params of the wrong shape: each method's decode error, as it words it.
			c = Call{pick("note", "own", "save", "wait", "account", "pr"), json.RawMessage(pick(`{"number":"x"}`, `"text"`, `[1,2]`, `{"Version":1.5}`, `{"reading":5}`, `7`, `{"ID":"c","State":"no base64!"}`))}
		}
		calls = append(calls, c)
	}
	// A state that isn't base64: Go keeps its error and saves nothing.
	return append(calls, Call{"save", json.RawMessage(`{"ID":"c","State":"no base64!"}`)})
}

// socketEnv checks this process is pointed at state, where the server's socket is, and keeps it from
// ever starting a real strip-owner: no app is registered and nothing is on PATH.
func socketEnv(t *testing.T) {
	if os.Getenv("XDG_STATE_HOME") == "" {
		t.Fatal("XDG_STATE_HOME names the server's state")
	}
	if p, err := records.Find("strip-owner"); err == nil {
		t.Fatalf("strip-owner is findable at %s: a failed dial would start it", p)
	}
}

func TestSocketCalls(t *testing.T) {
	dir := os.Getenv("CMP_DIR")
	if os.Getenv("CMP_SOCKET") != "calls" || dir == "" {
		t.Skip("CMP_SOCKET=calls writes the socket's requests")
	}
	write(t, filepath.Join(dir, "calls.json"), genCalls(t, 600))
}

// The fixed instant held blocks are drawn at, so a Go and a Rust server draw the same.
var drawnAt = time.Unix(base, 0)

func TestSocketServe(t *testing.T) {
	out := os.Getenv("CMP_OUT")
	if os.Getenv("CMP_SOCKET") != "serve" || out == "" {
		t.Skip("CMP_SOCKET=serve serves a fresh store until stopped")
	}
	socketEnv(t)
	if err := os.MkdirAll(records.Dir(), 0o700); err != nil {
		t.Fatal(err)
	}
	s, err := stripstore.Open(filepath.Join(records.Dir(), "state.db"))
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	server := stripstore.NewServer(s)
	var mu sync.Mutex
	var seen []string
	note := func(line string) {
		mu.Lock()
		defer mu.Unlock()
		seen = append(seen, line)
	}
	server.CheckHold = func(session string) {
		if held, ok := strings.CutSuffix(session, "-released"); ok {
			// The client let its holds go: wait until the server has seen them go.
			for deadline := time.Now().Add(5 * time.Second); server.Waiting(held) != "" && time.Now().Before(deadline); {
				time.Sleep(5 * time.Millisecond)
			}
			session = held
		}
		note(fmt.Sprintf("check-hold %s: waiting %q, held block %q", session, server.Waiting(session), server.WaitingOn(session, drawnAt)))
	}
	server.HookCame = func(session string) {
		note("hook came " + session)
		go func() {
			for deadline := time.Now().Add(5 * time.Second); time.Now().Before(deadline); time.Sleep(5 * time.Millisecond) {
				if server.WakeHook(session, "woken "+session) == nil {
					return
				}
			}
			note("the wake never went to " + session)
		}()
	}
	l, err := stripstore.Listen()
	if err != nil {
		t.Fatal(err)
	}
	server.Stop = func() { note("stopped"); l.Close() }
	server.Serve(l)
	mu.Lock()
	defer mu.Unlock()
	write(t, out, seen)
}

// answer is what a call answered: its result, and its error's words.
func answer(out json.RawMessage, err error) []string {
	e := ""
	if err != nil {
		e = err.Error()
	}
	return []string{string(out), e}
}

func TestSocketClient(t *testing.T) {
	dir, out := os.Getenv("CMP_DIR"), os.Getenv("CMP_OUT")
	if os.Getenv("CMP_SOCKET") != "client" || dir == "" || out == "" {
		t.Skip("CMP_SOCKET=client sends the requests to the server at XDG_STATE_HOME")
	}
	socketEnv(t)
	b, err := os.ReadFile(filepath.Join(dir, "calls.json"))
	if err != nil {
		t.Fatal(err)
	}
	var calls []Call
	if err := json.Unmarshal(b, &calls); err != nil {
		t.Fatal(err)
	}
	var answers [][]string
	for _, c := range calls {
		var got json.RawMessage
		err := records.Call(c.Method, c.Params, &got)
		answers = append(answers, answer(got, err))
	}
	// Holds: one, then two at once, each let go.
	release, err := records.Hold("s1", "pull-request watch o/r#1")
	answers = append(answers, answer(nil, err))
	records.Call("check-hold", "s1", nil)
	release()
	records.Call("check-hold", "s1-released", nil)
	first, err1 := records.Hold("s2", "wp wait AGT-1 AGT-2")
	second, err2 := records.Hold("s2", "landing tool #2")
	answers = append(answers, answer(nil, err1), answer(nil, err2))
	records.Call("check-hold", "s2", nil)
	first()
	second()
	records.Call("check-hold", "s2-released", nil)
	// A wake: the server answers the hook as it comes.
	text, err := records.WaitWake("s3")
	answers = append(answers, answer(json.RawMessage(text), err))
	var stopped json.RawMessage
	err = records.Call("stop", nil, &stopped)
	answers = append(answers, answer(stopped, err))
	write(t, out, answers)
}
