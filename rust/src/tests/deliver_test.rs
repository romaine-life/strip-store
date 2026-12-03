//! deliver_test.go, carried over.

use super::*;
use jiff::tz::{TimeZone, offset};
use strip_protocol::{
    Delivery, STAGE_APPLY, STAGE_CI, STAGE_DOWNSTREAM, STAGE_INSTALL, STAGE_RELEASE, STEP_APPLYING,
    STEP_COPYING, STEP_INSTALLING, STEP_READING, STEP_RELEASING, STEP_ROLLING_OUT, STEP_TAKING,
    StepDone, Target, WHOLE_PR,
};

fn pst() -> TimeZone {
    TimeZone::fixed(offset(-8))
}

/// Seconds since 1970 at a wall-clock time in PST.
fn day(y: i16, m: i8, d: i8, h: i8, min: i8) -> i64 {
    jiff::civil::date(y, m, d)
        .at(h, min, 0, 0)
        .to_zoned(pst())
        .unwrap()
        .timestamp()
        .as_second()
}

fn at(s: i64) -> jiff::Zoned {
    jiff::Timestamp::from_second(s).unwrap().to_zoned(pst())
}

fn step(stage: &str, at: i64, took: i64) -> StepDone {
    StepDone {
        stage: stage.into(),
        at,
        took,
    }
}

/// The post for a finished release (ATC-155) is data under "Release complete": a table, its
/// header empty (ATC-159), of each release linked, the PR by its title cut to fit and
/// linked, and its work package; then a row per step from opening the PR, in the order they
/// finished, with when, how long and how long it usually takes. The PR's own release is its
/// release run, as the strip times it; a step that took none of ours shows no time;
/// complete is timed from the merge.
#[test]
fn post_lists_each_step() {
    let day = day(2026, 11, 18, 16, 30);
    let mut n = Note {
        repo: "o/at-claude".into(),
        title: "Find-the-problem reviews: send gives Claude only the [reviewer's] | part for it (ATC-153)".into(),
        url: "https://forgejo/o/at-claude/pulls/154".into(),
        opened: day,
        ci_started: day + 60,
        ci_finished: day + 420,
        merged: day + 1080,
        release_started: day + 1100,
        released: day + 1500,
        ..Note::default()
    };
    let d = Delivery {
        done: true,
        ticket: "https://openproject.home.romaine.life/wp/ATC-153".into(),
        targets: vec![
            Target {
                repo: "o/at-claude".into(),
                tag: "v0.1.149".into(),
                release_url: "https://forgejo/o/at-claude/releases/tag/v0.1.149".into(),
                tool: "at-claude".into(),
                steps: vec![
                    step(STAGE_RELEASE, day + 1520, 440),
                    step(STAGE_INSTALL, day + 1860, 340),
                ],
                ..Target::default()
            },
            Target {
                repo: "o/at-home-tools".into(),
                needs: "o/at-claude v0.1.149".into(),
                tag: "v0.3.2".into(),
                released: true,
                steps: vec![step(STAGE_DOWNSTREAM, day + 1600, 0)],
                ..Target::default()
            },
            Target {
                repo: "o/mgba".into(),
                needs: "o/at-claude v0.1.149".into(),
                unreleased: "https://run/8".into(),
                released: true,
                steps: vec![step(STAGE_DOWNSTREAM, day + 1700, 100)],
                ..Target::default()
            },
        ],
        ..Delivery::default()
    };
    let usual = |_: &str, stage: &str| -> i64 {
        match stage {
            STAGE_CI => 300,
            WHOLE_PR => 1200,
            STAGE_RELEASE => 360,
            STAGE_INSTALL => 300,
            _ => 0,
        }
    };
    let want = r#"**Release complete**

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
| install at-claude | this PC's %LOCALAPPDATA%\\at-update\\tools.json (at-update's record) listed at-claude at v0.1.149 or later; strip-owner read no other PC's installs |"#;
    let got = d.post(&n, &usual, &at(day + 1900));
    assert_eq!(got, want);
    n.title = "Fix | the box".into();
    let got = d.post(&n, &usual, &at(day + 1900));
    assert!(
        got.contains(r"| PR | [Fix \| the box](https://forgejo/o/at-claude/pulls/154) |"),
        "a | in the title isn't escaped:\n{got}"
    );
    let untitled = Note {
        url: n.url.clone(),
        ..Note::default()
    };
    assert_eq!(
        untitled.cell(),
        n.url,
        "a PR with no title is named otherwise"
    );
}

/// Now names the step a delivery waits on and what it acts on, which the strip draws as an
/// icon and its subject (AGT-34), matching what Doing says in words.
#[test]
fn now_names_the_step_and_its_subject() {
    let usual = |repo: &str, stage: &str| -> i64 {
        if repo == "o/picker" && stage == STAGE_DOWNSTREAM {
            240
        } else {
            0
        }
    };
    let commit = "a".repeat(40);
    let t = |repo: &str| Target {
        repo: repo.into(),
        ..Target::default()
    };
    let cases: Vec<(Target, &str, &str, &str, i64)> = vec![
        (
            Target {
                needs: "o/lib v0.1.135".into(),
                ..t("o/picker")
            },
            "picker taking lib v0.1.135 · usually 4m",
            STEP_TAKING,
            "picker ← lib v0.1.135",
            240,
        ),
        (
            Target {
                needs: format!("o/lib {commit}"),
                ..t("o/home")
            },
            "Forgejo copying lib aaaaaaa",
            STEP_COPYING,
            "lib aaaaaaa",
            0,
        ),
        (t("o/tool"), "releasing tool", STEP_RELEASING, "tool", 0),
        (
            Target {
                released: true,
                apps: vec!["web".into()],
                ..t("o/site")
            },
            "web rolling out on the cluster",
            STEP_ROLLING_OUT,
            "web",
            0,
        ),
        (
            Target {
                released: true,
                ..t("o/infra")
            },
            "reading the cluster for infra",
            STEP_READING,
            "infra",
            0,
        ),
        (
            Target {
                released: true,
                deployed: true,
                applier: "homesvc/nas".into(),
                ..t("o/backup")
            },
            "homesvc/nas applying backup",
            STEP_APPLYING,
            "backup",
            0,
        ),
        (
            Target {
                released: true,
                deployed: true,
                applier: "avatars/home".into(),
                tag: "v0.1.0".into(),
                ..t("o/avatar-pack")
            },
            "avatars/home applying avatar-pack",
            STEP_APPLYING,
            "avatar-pack",
            0,
        ),
        (
            Target {
                released: true,
                deployed: true,
                applier: "homesvc/nas".into(),
                applied: true,
                tool: "at-home-tools".into(),
                tag: "v0.3.2".into(),
                ..t("o/at-home-tools")
            },
            "installing at-home-tools v0.3.2",
            STEP_INSTALLING,
            "at-home-tools v0.3.2",
            0,
        ),
        (
            Target {
                released: true,
                deployed: true,
                tool: "tool".into(),
                tag: "v1.0.4".into(),
                ..t("o/tool")
            },
            "installing tool v1.0.4",
            STEP_INSTALLING,
            "tool v1.0.4",
            0,
        ),
        (
            Target {
                released: true,
                deployed: true,
                ..t("o/done")
            },
            "delivering",
            "",
            "",
            0,
        ),
    ];
    for (target, doing, step, subject, took) in cases {
        let d = Delivery {
            targets: vec![target.clone()],
            ..Delivery::default()
        };
        let (s, subj, t, late) = d.now(&usual);
        let words = d.doing(&usual);
        assert!(
            words == doing && s == step && subj == subject && t == took && late == 0,
            "{target:?}: {words:?} {s:?} {subj:?} {t} {late}"
        );
    }
}

/// A late step reaches the strip's view of the PR, and its being late isn't a problem: the
/// session isn't woken and stays held, waiting on strip-owner (AGT-83).
#[test]
fn a_late_step_is_in_the_view_and_no_problem() {
    let (s, _path, _t) = open();
    let n = Note {
        host: "forge".into(),
        repo: "o/tool".into(),
        number: 1,
        url: "https://pr/1".into(),
        state: "merged".into(),
        merge: "m1".into(),
        merged: 100,
        session: "s".into(),
        pane: "%1".into(),
        ..Note::default()
    };
    s.note(n.clone()).unwrap();
    s.hand(&n).unwrap();
    let d = Delivery {
        targets: vec![Target {
            repo: "o/tool".into(),
            since: 100,
            late: 1800,
            ..Target::default()
        }],
        ..Delivery::default()
    };
    s.deliver(&n, d, "").unwrap();
    let v = s.pr(&n.url).expect("no view");
    assert!(
        v.delivery_step == STEP_RELEASING && v.delivery_late == 1800 && v.problem.is_empty(),
        "{v:?}"
    );
    assert_eq!(
        s.waiting("s"),
        "releasing tool",
        "the session isn't held on the late step"
    );
}

/// A repo that publishes no release, delivered by the runs on its merge commit, shows that
/// run as main CI, both in the table of what released and in the steps, rather than "none"
/// beside a step called its release (AGT-42).
#[test]
fn post_names_main_ci_for_a_repo_with_no_release() {
    let day = day(2026, 11, 18, 18, 55);
    let n = Note {
        repo: "o/home".into(),
        title: "Wake the window".into(),
        url: "https://forgejo/o/home/pulls/522".into(),
        opened: day,
        merged: day + 780,
        release_started: day + 940,
        released: day + 976,
        release_run: "https://forgejo/o/home/actions/runs/1227".into(),
        ..Note::default()
    };
    let d = Delivery {
        done: true,
        targets: vec![Target {
            repo: "o/home".into(),
            released: true,
            steps: vec![step(STAGE_RELEASE, day + 976, 36)],
            ..Target::default()
        }],
        ..Delivery::default()
    };
    let usual = |_: &str, _: &str| -> i64 { 0 };
    let got = d.post(&n, &usual, &at(day + 1400));
    for want in [
        "| main CI | home [passed](https://forgejo/o/home/actions/runs/1227) |",
        "| main CI home | 7:11 PM | 36s |  |",
    ] {
        assert!(got.contains(want), "no {want:?} in\n{got}");
    }
    assert!(
        !got.contains("none") && !got.contains("| release"),
        "a repo with no release is still called released or none:\n{got}"
    );
}

/// A repo homesvc applies on the NAS with no release of its own is delivered by that apply:
/// the post names the commit it applied and the applier, not a release of none, and lists
/// the applier's step (AHT-177).
#[test]
fn post_names_the_commit_the_nas_applied() {
    let day = day(2026, 11, 19, 10, 0);
    let commit = "0123456789abcdef0123456789abcdef01234567";
    let n = Note {
        host: "forgejo.romaine.life".into(),
        repo: "o/nas-backup".into(),
        title: "Back up the photos".into(),
        url: "https://forgejo.romaine.life/o/nas-backup/pulls/12".into(),
        opened: day,
        merged: day + 600,
        ..Note::default()
    };
    let d = Delivery {
        done: true,
        targets: vec![Target {
            repo: "o/nas-backup".into(),
            released: true,
            followed: true,
            deployed: true,
            applied: true,
            applier: "homesvc/nas".into(),
            applied_commit: commit.into(),
            steps: vec![
                step(STAGE_RELEASE, day + 605, 0),
                step(STAGE_APPLY, day + 725, 120),
            ],
            ..Target::default()
        }],
        ..Delivery::default()
    };
    let usual = |_: &str, stage: &str| -> i64 { if stage == STAGE_APPLY { 90 } else { 0 } };
    let got = d.post(&n, &usual, &at(day + 800));
    for want in [
        format!(
            "| homesvc/nas | nas-backup applied [0123456](https://forgejo.romaine.life/o/nas-backup/commit/{commit}) |"
        ),
        "| homesvc/nas nas-backup | 10:12 AM | 2m | 2m |".to_string(),
        "| complete | 10:12 AM | 2m |  |".to_string(),
    ] {
        assert!(got.contains(&want), "no {want:?} in\n{got}");
    }
    assert!(
        !got.contains("none"),
        "a repo the NAS applied is called released as none:\n{got}"
    );
}
