package stripstore

import (
	"os"
	"path/filepath"
	"runtime"
	"testing"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// serveWakes serves a store's server on a socket of its own, as strip-owner does.
func serveWakes(t *testing.T) *Server {
	t.Helper()
	// A unix socket's path is short: /tmp where there is one (macOS's TMPDIR is
	// long), the system's temp folder on Windows, which has no /tmp.
	dir := "/tmp"
	if runtime.GOOS == "windows" {
		dir = ""
	}
	base, err := os.MkdirTemp(dir, "wake")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(base) })
	t.Setenv("XDG_STATE_HOME", base)
	if err := os.MkdirAll(records.Dir(), 0700); err != nil {
		t.Fatal(err)
	}
	s := NewServer(landingStore(t, filepath.Join(t.TempDir(), "state.db")))
	l, err := listen()
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { l.Close() })
	go s.Serve(l)
	return s
}

// waitHook starts a pr-wake hook for session and waits until the server has it.
func waitHook(t *testing.T, s *Server, came chan string, session string) chan string {
	t.Helper()
	heard := make(chan string, 1)
	go func() {
		text, err := records.WaitWake(session)
		if err != nil {
			text = "error: " + err.Error()
		}
		heard <- text
	}()
	select {
	case got := <-came:
		if got != session {
			t.Fatalf("hook came for %q", got)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("the hook never came")
	}
	return heard
}

// A Claude in a tmux pane hears its wake through its waiting pr-wake hook; a newer hook
// takes over from an older one, which ends with nothing, and with no hook waiting the
// wake is refused, so strip-owner keeps it for the next.
func TestAWakeGoesToTheSessionsNewestHook(t *testing.T) {
	s := serveWakes(t)
	came := make(chan string, 4)
	s.HookCame = func(session string) { came <- session }
	if err := s.WakeHook("one", "CI failed"); err == nil {
		t.Fatal("a wake with no hook waiting went")
	}
	older := waitHook(t, s, came, "one")
	newer := waitHook(t, s, came, "one")
	if got := <-older; got != "" {
		t.Fatalf("the older hook heard %q", got)
	}
	if err := s.WakeHook("one", "CI failed"); err != nil {
		t.Fatal(err)
	}
	if got := <-newer; got != "CI failed" {
		t.Fatalf("heard %q", got)
	}
	if err := s.WakeHook("one", "again"); err == nil {
		t.Fatal("a wake went to a hook that had already heard")
	}
}
