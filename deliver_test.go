package stripstore

import (
	"strings"
	"testing"
	"time"

	"forgejo.romaine.life/romaine-life/strip-protocol"
)

// The post for a finished release (ATC-155) is data under "Release complete": a table, its header empty (ATC-159), of
// each release linked, the PR by its title cut to fit and linked, and its work package;
// then a row per step from opening the PR, in the order they finished, with when, how
// long and how long it usually takes. The PR's own release is its release run, as the
// strip times it; a step that took none of ours shows no time; complete is timed from
// the merge.
func TestPostListsEachStep(t *testing.T) {
	zone := time.FixedZone("PST", -8*3600)
	day := time.Date(2026, 11, 18, 16, 30, 0, 0, zone).Unix()
	n := records.Note{Repo: "o/at-claude", Title: "Find-the-problem reviews: send gives Claude only the [reviewer's] | part for it (ATC-153)", URL: "https://forgejo/o/at-claude/pulls/154",
		Opened: day, CIStarted: day + 60, CIFinished: day + 420, Merged: day + 1080,
		ReleaseStarted: day + 1100, Released: day + 1500}
	d := records.Delivery{Done: true, Ticket: "https://openproject.home.romaine.life/wp/ATC-153", Targets: []records.Target{
		{Repo: "o/at-claude", Tag: "v0.1.149", ReleaseURL: "https://forgejo/o/at-claude/releases/tag/v0.1.149", Tool: "at-claude",
			Steps: []records.StepDone{{Stage: records.StageRelease, At: day + 1520, Took: 440}, {Stage: records.StageInstall, At: day + 1860, Took: 340}}},
		{Repo: "o/at-home-tools", Needs: "o/at-claude v0.1.149", Tag: "v0.3.2", Released: true,
			Steps: []records.StepDone{{Stage: records.StageDownstream, At: day + 1600}}},
		{Repo: "o/mgba", Needs: "o/at-claude v0.1.149", Unreleased: "https://run/8", Released: true,
			Steps: []records.StepDone{{Stage: records.StageDownstream, At: day + 1700, Took: 100}}},
	}}
	usual := func(repo, stage string) int64 {
		return map[string]int64{records.StageCI: 300, records.WholePR: 1200, records.StageRelease: 360, records.StageInstall: 300}[stage]
	}
	want := `**Release complete**

| | |
|---|---|
| release | at-claude [v0.1.149](https://forgejo/o/at-claude/releases/tag/v0.1.149) |
| release | at-home-tools v0.3.2 |
| release | mgba: none ([run](https://run/8)) |
| PR | [Find-the-problem reviews: send gives Claude only the \[revie…](https://forgejo/o/at-claude/pulls/154) |
| ticket | [ATC-153](https://openproject.home.romaine.life/wp/ATC-153) |

<!-- side-by-side -->

| step | at | took | usual |
|---|---|---|---|
| opened | 4:30 PM |  |  |
| CI | 4:37 PM | 6m | 5m |
| merged | 4:48 PM | 18m | 20m |
| release at-claude | 4:55 PM | 7m | 6m |
| release at-home-tools | 4:56 PM |  |  |
| release mgba | 4:58 PM | 2m |  |
| install at-claude | 5:01 PM | 6m | 5m |
| complete | 5:01 PM | 13m |  |

<!-- for-claude -->

| | |
|---|---|
| release at-claude | at-claude's release run published v0.1.149 |
| release at-home-tools | at-home-tools's main took up at-claude v0.1.149; at-home-tools's release run published v0.3.2 |
| release mgba | mgba's main took up at-claude v0.1.149; its run passed and made no release of it, so nothing of mgba is released or installed |
| install at-claude | this PC's %LOCALAPPDATA%\\at-update\\tools.json (at-update's record) listed at-claude at v0.1.149 or later; strip-owner read no other PC's installs |`
	if got := d.Post(n, usual, time.Unix(day+1900, 0).In(zone)); got != want {
		t.Fatalf("got\n%s\n\nwant\n%s", got, want)
	}
	n.Title = "Fix | the box"
	if got := d.Post(n, usual, time.Unix(day+1900, 0).In(zone)); !strings.Contains(got, `| PR | [Fix \| the box](https://forgejo/o/at-claude/pulls/154) |`) {
		t.Fatalf("a | in the title isn't escaped:\n%s", got)
	}
	if got := (records.Note{URL: n.URL}).Cell(); got != n.URL {
		t.Fatalf("a PR with no title is named %q", got)
	}
}

// Now names the step a delivery waits on and what it acts on, which the strip draws as an
// icon and its subject (AGT-34), matching what Doing says in words.
func TestNowNamesTheStepAndItsSubject(t *testing.T) {
	usual := func(repo, stage string) int64 {
		if repo == "o/picker" && stage == records.StageDownstream {
			return 240
		}
		return 0
	}
	commit := strings.Repeat("a", 40)
	for _, c := range []struct {
		target               records.Target
		doing, step, subject string
		took                 int64
	}{
		{records.Target{Repo: "o/picker", Needs: "o/lib v0.1.135"}, "picker taking lib v0.1.135 · usually 4m", records.StepTaking, "picker ← lib v0.1.135", 240},
		{records.Target{Repo: "o/home", Needs: "o/lib " + commit}, "Forgejo copying lib aaaaaaa", records.StepCopying, "lib aaaaaaa", 0},
		{records.Target{Repo: "o/tool"}, "releasing tool", records.StepReleasing, "tool", 0},
		{records.Target{Repo: "o/site", Released: true, Apps: []string{"web"}}, "web rolling out on the cluster", records.StepRollingOut, "web", 0},
		{records.Target{Repo: "o/infra", Released: true}, "reading the cluster for infra", records.StepReading, "infra", 0},
		{records.Target{Repo: "o/backup", Released: true, Deployed: true, Applier: "homesvc/nas"}, "homesvc/nas applying backup", records.StepApplying, "backup", 0},
		{records.Target{Repo: "o/avatar-pack", Released: true, Deployed: true, Applier: "avatars/home", Tag: "v0.1.0"}, "avatars/home applying avatar-pack", records.StepApplying, "avatar-pack", 0},
		{records.Target{Repo: "o/at-home-tools", Released: true, Deployed: true, Applier: "homesvc/nas", Applied: true, Tool: "at-home-tools", Tag: "v0.3.2"}, "installing at-home-tools v0.3.2", records.StepInstalling, "at-home-tools v0.3.2", 0},
		{records.Target{Repo: "o/tool", Released: true, Deployed: true, Tool: "tool", Tag: "v1.0.4"}, "installing tool v1.0.4", records.StepInstalling, "tool v1.0.4", 0},
		{records.Target{Repo: "o/done", Released: true, Deployed: true}, "delivering", "", "", 0},
	} {
		d := records.Delivery{Targets: []records.Target{c.target}}
		step, subject, took, late := d.Now(usual)
		if doing := d.Doing(usual); doing != c.doing || step != c.step || subject != c.subject || took != c.took || late != 0 {
			t.Errorf("%+v: %q %q %q %d %d", c.target, doing, step, subject, took, late)
		}
	}
}

// A late step reaches the strip's view of the PR, and its being late isn't a problem: the
// session isn't woken and stays held, waiting on strip-owner (AGT-83).
func TestALateStepIsInTheViewAndNoProblem(t *testing.T) {
	s, _ := open(t)
	n := records.Note{Host: "forge", Repo: "o/tool", Number: 1, URL: "https://pr/1", State: "merged", Merge: "m1", Merged: 100, Session: "s", Pane: "%1"}
	if _, err := s.Note(n); err != nil {
		t.Fatal(err)
	}
	if err := s.Hand(n); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Deliver(n, records.Delivery{Targets: []records.Target{{Repo: "o/tool", Since: 100, Late: 1800}}}, ""); err != nil {
		t.Fatal(err)
	}
	v, ok := s.PR(n.URL)
	if !ok || v.DeliveryStep != records.StepReleasing || v.DeliveryLate != 1800 || v.Problem != "" {
		t.Fatalf("%+v %v", v, ok)
	}
	if got := s.Waiting("s"); got != "releasing tool" {
		t.Fatalf("the session isn't held on the late step: %q", got)
	}
}

// A repo that publishes no release, delivered by the runs on its merge commit, shows that
// run as main CI, both in the table of what released and in the steps, rather than
// "none" beside a step called its release (AGT-42).
func TestPostNamesMainCIForARepoWithNoRelease(t *testing.T) {
	zone := time.FixedZone("PST", -8*3600)
	day := time.Date(2026, 11, 18, 18, 55, 0, 0, zone).Unix()
	n := records.Note{Repo: "o/home", Title: "Wake the window", URL: "https://forgejo/o/home/pulls/522",
		Opened: day, Merged: day + 780, ReleaseStarted: day + 940, Released: day + 976,
		ReleaseRun: "https://forgejo/o/home/actions/runs/1227"}
	d := records.Delivery{Done: true, Targets: []records.Target{
		{Repo: "o/home", Released: true, Steps: []records.StepDone{{Stage: records.StageRelease, At: day + 976, Took: 36}}},
	}}
	usual := func(repo, stage string) int64 { return 0 }
	got := d.Post(n, usual, time.Unix(day+1400, 0).In(zone))
	for _, want := range []string{
		"| main CI | home [passed](https://forgejo/o/home/actions/runs/1227) |",
		"| main CI home | 7:11 PM | 36s |  |",
	} {
		if !strings.Contains(got, want) {
			t.Errorf("no %q in\n%s", want, got)
		}
	}
	if strings.Contains(got, "none") || strings.Contains(got, "| release") {
		t.Errorf("a repo with no release is still called released or none:\n%s", got)
	}
}

// A repo homesvc applies on the NAS with no release of its own is delivered by that
// apply: the post names the commit it applied and the applier, not a release of none, and
// lists the applier's step (AHT-177).
func TestPostNamesTheCommitTheNASApplied(t *testing.T) {
	zone := time.FixedZone("PST", -8*3600)
	day := time.Date(2026, 11, 19, 10, 0, 0, 0, zone).Unix()
	commit := "0123456789abcdef0123456789abcdef01234567"
	n := records.Note{Host: "forgejo.romaine.life", Repo: "o/nas-backup", Title: "Back up the photos", URL: "https://forgejo.romaine.life/o/nas-backup/pulls/12",
		Opened: day, Merged: day + 600}
	d := records.Delivery{Done: true, Targets: []records.Target{
		{Repo: "o/nas-backup", Released: true, Followed: true, Deployed: true, Applied: true, Applier: "homesvc/nas", AppliedCommit: commit,
			Steps: []records.StepDone{{Stage: records.StageRelease, At: day + 605}, {Stage: records.StageApply, At: day + 725, Took: 120}}},
	}}
	usual := func(repo, stage string) int64 { return map[string]int64{records.StageApply: 90}[stage] }
	got := d.Post(n, usual, time.Unix(day+800, 0).In(zone))
	// The applier's row links the commit it applied; how it words it is strip-protocol's,
	// pinned there (SO-12).
	for _, want := range []string{
		"| homesvc/nas | nas-backup ",
		"](https://forgejo.romaine.life/o/nas-backup/commit/" + commit + ") |",
		"| homesvc/nas nas-backup | 10:12 AM | 2m | 2m |",
		"| complete | 10:12 AM | 2m |  |",
	} {
		if !strings.Contains(got, want) {
			t.Errorf("no %q in\n%s", want, got)
		}
	}
	if strings.Contains(got, "none") {
		t.Errorf("a repo the NAS applied is called released as none:\n%s", got)
	}
}
