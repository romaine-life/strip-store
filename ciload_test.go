package stripstore

import (
	"path/filepath"
	"testing"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

func TestAJobKeepsWhenItWasFirstSeenWaiting(t *testing.T) {
	held := records.CILoad{}.Next(100, []records.CIJob{{ID: 1, Status: "waiting"}, {ID: 2, Status: "running"}}, nil)
	if held.Jobs[0].Seen != 100 || held.Jobs[1].Seen != 0 {
		t.Fatalf("first reading: %+v", held.Jobs)
	}
	next := held.Next(400, []records.CIJob{{ID: 1, Status: "waiting"}, {ID: 3, Status: "waiting"}}, nil)
	if next.Jobs[0].Seen != 100 || next.Jobs[1].Seen != 400 || next.OldestWait() != 100 {
		t.Fatalf("second reading: %+v", next.Jobs)
	}
	if running, waiting := next.Count(); running != 0 || waiting != 2 {
		t.Fatalf("count = %d running, %d waiting", running, waiting)
	}
	if next.Failed != 0 || next.Observed != 400 {
		t.Fatalf("a read that worked: %+v", next)
	}
}

func TestTheLineIsInEachRepoOrderOfTheLabel(t *testing.T) {
	held := records.CILoad{Queue: []records.QueuedPR{{Repo: "o/b", Number: 9, URL: "b9", Since: 50}}}
	next := held.Next(100, nil, []records.QueuedPR{
		{Repo: "o/b", Number: 7, URL: "b7", Since: 80},
		{Repo: "o/a", Number: 1, URL: "a1", Since: 90},
		{Repo: "o/b", Number: 9, URL: "b9"},
	})
	var got []string
	for _, q := range next.Queue {
		got = append(got, q.URL)
	}
	if want := []string{"a1", "b9", "b7"}; len(got) != 3 || got[0] != want[0] || got[1] != want[1] || got[2] != want[2] {
		t.Fatalf("queue = %v, want %v", got, want)
	}
	if known := next.Known(); known["b9"] != 50 || len(known) != 3 {
		t.Fatalf("known = %v", known)
	}
}

func TestTheCILoadOutlivesARestart(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state.db")
	s, err := Open(path)
	if err != nil {
		t.Fatal(err)
	}
	if _, ok := s.CILoad(); ok {
		t.Fatal("a new store has a CI load")
	}
	if err := s.SetCILoad(records.CILoad{Observed: 5, Jobs: []records.CIJob{{ID: 1, Status: "waiting", Seen: 3}}}); err != nil {
		t.Fatal(err)
	}
	s.Close()
	s, err = Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	l, ok := s.CILoad()
	if !ok || l.Observed != 5 || l.OldestWait() != 3 {
		t.Fatalf("after a restart: %+v, %v", l, ok)
	}
}

func TestAJobsRunIsReadFromItsPage(t *testing.T) {
	for page, want := range map[string]int{
		"https://forgejo.romaine.life/romaine-life/pipeline-templates/actions/runs/932/jobs/0/attempt/1": 932,
		"https://f/o/r/actions/runs/7":        7,
		"https://f/o/r/actions/runs/x/jobs/0": 0,
		"":                                    0,
	} {
		if got := (records.CIJob{URL: page}).Run(); got != want {
			t.Errorf("Run(%q) = %d, want %d", page, got, want)
		}
	}
	l := records.CILoad{Jobs: []records.CIJob{
		{ID: 1, Repo: "o/a", URL: "https://f/o/a/actions/runs/5/jobs/0/attempt/1"},
		{ID: 2, Repo: "o/b", URL: "https://f/o/b/actions/runs/5/jobs/0/attempt/1"},
	}}.WithoutRun("o/a", 5)
	if len(l.Jobs) != 1 || l.Jobs[0].ID != 2 {
		t.Fatalf("WithoutRun took the other repo's run 5 too: %+v", l.Jobs)
	}
}
