package stripstore

import (
	"slices"
	"strings"
	"testing"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// ATC-223: a PR's steps to come are the ones the last PR delivered on its repo went
// through that it hasn't reached, in their order, named as they show once done.
func TestStepsToComeFollowTheLastDelivery(t *testing.T) {
	last := &row{Note: records.Note{Host: "forgejo", Repo: "o/r", Number: 1, State: "merged", Opened: 100, CIStarted: 110, CIFinished: 200,
		Merged: 300, Release: records.CheckPassed, ReleaseStarted: 310, Released: 400}, land: true,
		delivery: records.Delivery{Done: true, Targets: []records.Target{{Repo: "o/r", Tool: "r", Steps: []records.StepDone{{Stage: records.StageInstall, At: 500, Took: 60}}}}}}
	older := &row{Note: records.Note{Host: "forgejo", Repo: "o/r", Number: 0, State: "merged", Opened: 10, Merged: 20}, land: true,
		delivery: records.Delivery{Done: true, Targets: []records.Target{{Repo: "o/r", Tool: "r", Steps: []records.StepDone{{Stage: records.StageCluster, At: 30}}}}}}
	elsewhere := &row{Note: records.Note{Host: "forgejo", Repo: "o/other", Number: 9, State: "merged", Opened: 100, Merged: 900}, land: true,
		delivery: records.Delivery{Done: true, Targets: []records.Target{{Repo: "o/other", Tool: "x", Steps: []records.StepDone{{Stage: records.StageInstall, At: 950}}}}}}
	now := &row{Note: records.Note{Host: "forgejo", Repo: "o/r", Number: 2, State: "CI running", Opened: 1000, CIStarted: 1010}, land: true}
	s := &Store{prs: map[string]*row{"1": last, "0": older, "9": elsewhere, "2": now}, timings: map[string][]records.Timing{"o/r" + string(rune(0)) + records.StageInstall: {{Seconds: 60}}}}
	steps := func(r *row) []string {
		var names []string
		for _, c := range s.view(r).ToCome {
			names = append(names, c.Step)
		}
		return names
	}
	if got, want := steps(now), []string{"merged", "release", "install r"}; !slices.Equal(got, want) {
		t.Errorf("under CI, to come: %q, want %q", got, want)
	}
	if post := s.HoldPost("2", false, nil, time.Unix(1100, 0)); !strings.Contains(post, "| CI | ") || !strings.Contains(post, "| merged |  |  | ") || !strings.Contains(post, "| install r |  |  | 1m |") {
		t.Errorf("the held post doesn't list the steps to come after its own:\n%s", post)
	}
	now.State, now.Merged, now.Release, now.ReleaseStarted = "merged", 1100, records.CheckWaiting, 1110
	now.delivery = records.Delivery{Targets: []records.Target{{Repo: "o/r", Tool: "r"}}}
	if got, want := steps(now), []string{"install r"}; !slices.Equal(got, want) {
		t.Errorf("releasing, to come: %q, want %q", got, want)
	}
	now.delivery.Done = true
	if got := steps(now); len(got) != 0 {
		t.Errorf("delivered, still to come: %q", got)
	}
	if got := steps(&row{Note: records.Note{Host: "forgejo", Repo: "o/new", Number: 1, State: "CI running"}}); len(got) != 0 {
		t.Errorf("on a repo nothing was delivered on, to come: %q", got)
	}
}
