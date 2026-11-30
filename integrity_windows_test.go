//go:build windows

package stripstore

import (
	"net"
	"os"
	"os/exec"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
	"unsafe"

	"forgejo.romaine.life/romaine-life/strip-protocol"
	"golang.org/x/sys/windows"
)

// lowHelper names the scenario a copy of this test binary runs at Low integrity
// (TestLowHelper), as a Claude session's tools run.
const lowHelper = "RECORDS_LOW_HELPER"

// runLow runs scenario in a copy of this test binary at Low integrity, with state as its
// XDG_STATE_HOME, and returns what it printed; the scenario failing fails the test.
func runLow(t *testing.T, scenario, state string) string {
	t.Helper()
	var own windows.Token
	if err := windows.OpenProcessToken(windows.CurrentProcess(),
		windows.TOKEN_DUPLICATE|windows.TOKEN_QUERY|windows.TOKEN_ADJUST_DEFAULT|windows.TOKEN_ASSIGN_PRIMARY, &own); err != nil {
		t.Fatal(err)
	}
	defer own.Close()
	var low windows.Token
	if err := windows.DuplicateTokenEx(own, 0, nil, windows.SecurityImpersonation, windows.TokenPrimary, &low); err != nil {
		t.Fatal(err)
	}
	defer low.Close()
	sid, err := windows.CreateWellKnownSid(windows.WinLowLabelSid)
	if err != nil {
		t.Fatal(err)
	}
	label := windows.Tokenmandatorylabel{Label: windows.SIDAndAttributes{Sid: sid, Attributes: windows.SE_GROUP_INTEGRITY}}
	if err := windows.SetTokenInformation(low, windows.TokenIntegrityLevel, (*byte)(unsafe.Pointer(&label)), label.Size()); err != nil {
		t.Fatal(err)
	}
	cmd := exec.Command(os.Args[0], "-test.run=^TestLowHelper$", "-test.v")
	cmd.Env = append(os.Environ(), lowHelper+"="+scenario, "XDG_STATE_HOME="+state)
	cmd.SysProcAttr = &syscall.SysProcAttr{Token: syscall.Token(low), HideWindow: true, CreationFlags: windows.CREATE_NO_WINDOW}
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("the Low helper's %s failed: %v\n%s", scenario, err, out)
	}
	return string(out)
}

// TestLowHelper is the Low side of the tests below, run only by runLow.
func TestLowHelper(t *testing.T) {
	scenario := os.Getenv(lowHelper)
	if scenario == "" {
		t.Skip("run at Low integrity by runLow")
	}
	if got := records.OwnLevel(); got >= records.LevelMedium {
		t.Fatalf("the helper runs at %#x, not Low", got)
	}
	switch scenario {
	case "peer":
		// What a session's tools ask is answered.
		var n *records.Note
		if err := records.Call("pr", "https://forgejo.romaine.life/o/r/pulls/1", &n); err != nil {
			t.Fatalf("a Low peer's PR read was refused: %v", err)
		}
		if err := records.Call("note", records.Note{Host: "forgejo.romaine.life", Repo: "o/r", Number: 1, URL: "https://forgejo.romaine.life/o/r/pulls/1", State: "open", Head: "0123abc"}, nil); err != nil {
			t.Fatalf("a Low peer's note was refused: %v", err)
		}
		// What isn't, isn't.
		if err := records.Call("stop", nil, nil); err == nil || !strings.Contains(err.Error(), "Low integrity") {
			t.Fatalf("a Low peer's stop answered %v", err)
		}
		if err := records.Call("note", records.Note{Repo: "o/r", Number: 1, Head: "--upload-pack=calc"}, nil); err == nil || !strings.Contains(err.Error(), "commit id") {
			t.Fatalf("a Low peer's note with an option for a head answered %v", err)
		}
		t.Log("low peer: allowed and refused as expected")
	default:
		t.Fatalf("no scenario %q", scenario)
	}
}

// serveLabelled serves a server on a socket of its own, labelled as strip-owner labels it.
func serveLabelled(t *testing.T) (*Server, string) {
	t.Helper()
	base, err := os.MkdirTemp("", "lo") // a socket's path has a short limit
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { os.RemoveAll(base) })
	t.Setenv("XDG_STATE_HOME", base)
	if err := os.MkdirAll(records.Dir(), 0700); err != nil {
		t.Fatal(err)
	}
	s, _ := open(t)
	server := NewServer(s)
	l, err := listen()
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { l.Close() })
	if err := LabelSocket(); err != nil {
		t.Fatal(err)
	}
	go server.Serve(l)
	return server, base
}

// A Low peer reaches the labelled socket and is answered a session tool's requests, and
// refused stop and a note whose head would be an option to git; a peer at Medium or
// above, this test's own process when it is one, still stops the owner.
func TestALowPeerIsAnsweredOnlyWhatSessionsAsk(t *testing.T) {
	server, base := serveLabelled(t)
	stopped := make(chan struct{}, 1)
	server.Stop = func() { stopped <- struct{}{} }
	var mu sync.Mutex
	var refused []string
	server.Refused = func(method string, _ error) {
		mu.Lock()
		defer mu.Unlock()
		refused = append(refused, method)
	}
	runLow(t, "peer", base)
	select {
	case <-stopped:
		t.Fatal("a Low peer stopped the owner")
	default:
	}
	mu.Lock()
	defer mu.Unlock()
	if len(refused) != 2 || refused[0] != "stop" || refused[1] != "note" {
		t.Fatalf("refused %v, want stop and the bad note", refused)
	}
	if records.OwnLevel() < records.LevelMedium {
		return // run from a Low session: there is no Medium peer to be
	}
	if err := records.Call("stop", nil, nil); err != nil {
		t.Fatalf("a Medium peer's stop answered %v", err)
	}
	select {
	case <-stopped:
	default:
		t.Fatal("a Medium peer's stop didn't reach the owner")
	}
}

// A peer whose level can't be read is Low: no such process, one that started after the
// connection came (a reused id), or a connection with no socket to ask.
func TestAnUnreadablePeerIsLow(t *testing.T) {
	// Windows' process ids are multiples of 4, so 1 is never one.
	if got := processLevel(1, time.Now()); got != records.LevelLow {
		t.Fatalf("no such process: %#x", got)
	}
	self := uint32(os.Getpid())
	if got := processLevel(self, time.Unix(0, 0)); got != records.LevelLow {
		t.Fatalf("a process started after its connection came: %#x", got)
	}
	if got, want := processLevel(self, time.Now()), records.OwnLevel(); got != want {
		t.Fatalf("this process reads as %#x, its token says %#x", got, want)
	}
	a, b := net.Pipe()
	defer a.Close()
	defer b.Close()
	if got := peerLevel(a, time.Now()); got != records.LevelLow {
		t.Fatalf("a pipe: %#x", got)
	}
}
