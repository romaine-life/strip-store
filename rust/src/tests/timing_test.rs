//! timing_test.go, carried over.

use super::*;
use crate::store::{SCHEMA, TIMINGS_KEPT};
use strip_protocol::{
    CHECK_FAILED, CHECK_PASSED, CHECK_RUNNING, CHECK_SKIPPED, Check, Timing, WHOLE_PR,
};

fn build(state: &str, took: i64) -> Check {
    Check {
        name: "CI / build".into(),
        state: state.into(),
        took,
        ..Check::default()
    }
}

fn prs(s: &Store) -> Vec<Note> {
    s.conversation("c", "s").prs.unwrap_or_default()
}

#[test]
fn checks_survive_a_restart_and_a_tool_that_did_not_read_them() {
    let (s, path, _t) = open();
    let n = Note {
        repo: "o/r".into(),
        number: 1,
        url: "u".into(),
        state: "CI running".into(),
        updated: 5,
        session: "s".into(),
        head: "abc".into(),
        opened: 3,
        checks: vec![Check {
            name: "CI / build".into(),
            state: CHECK_RUNNING.into(),
            started: 4,
            ..Check::default()
        }],
        ..Note::default()
    };
    s.note(n).unwrap();
    s.note(Note {
        repo: "o/r".into(),
        number: 1,
        url: "u".into(),
        state: "conflict".into(),
        updated: 6,
        session: "s".into(),
        ..Note::default()
    })
    .unwrap();
    s.close().unwrap();
    let s = Store::open(&path).unwrap();
    let got = prs(&s).remove(0);
    assert!(
        got.head == "abc" && got.opened == 3 && got.checks.len() == 1 && got.checks[0].started == 4,
        "lost the read: {got:?}"
    );
}

#[test]
fn a_check_moving_is_a_change() {
    let (s, _path, _t) = open();
    let mut n = Note {
        repo: "o/r".into(),
        number: 1,
        url: "u".into(),
        state: "CI running".into(),
        updated: 5,
        head: "abc".into(),
        checks: vec![build(CHECK_RUNNING, 0)],
        ..Note::default()
    };
    s.note(n.clone()).unwrap();
    n.checks = vec![build(CHECK_PASSED, 9)];
    assert!(s.note(n).unwrap(), "not a change");
}

#[test]
fn usual_is_the_median_of_what_ran() {
    let (s, _path, _t) = open();
    for (i, took) in [10i64, 500, 30].into_iter().enumerate() {
        let n = Note {
            repo: "o/r".into(),
            number: i as i64 + 1,
            url: format!("u{i}"),
            state: "merged".into(),
            updated: 50,
            session: "s".into(),
            head: format!("h{i}"),
            opened: 100,
            merged: 100 + took,
            checks: vec![
                build(CHECK_PASSED, took),
                Check {
                    name: "CI / pcs".into(),
                    state: CHECK_SKIPPED.into(),
                    ..Check::default()
                },
            ],
            ..Note::default()
        };
        for _ in 0..2 {
            // read twice, counted once
            s.note(n.clone()).unwrap();
        }
    }
    // None of these say how long anything takes.
    let nothing = [
        Note {
            head: "failed".into(),
            checks: vec![build(CHECK_FAILED, 9000)],
            ..Note::default()
        },
        Note {
            head: "unfinished".into(),
            opened: 1,
            merged: 9000,
            state: "merged".into(),
            checks: vec![build(CHECK_RUNNING, 0)],
            ..Note::default()
        },
        Note {
            head: "no checks".into(),
            opened: 1,
            merged: 9000,
            state: "merged".into(),
            ..Note::default()
        },
    ];
    for (i, mut n) in nothing.into_iter().enumerate() {
        n.repo = "o/r".into();
        n.number = 10 + i as i64;
        n.url = format!("x{i}");
        n.updated = 60;
        n.session = "s".into();
        s.note(n).unwrap();
    }
    for p in prs(&s) {
        assert_eq!(p.usual, 30, "whole PR usually");
        for check in &p.checks {
            let want = if check.name == "CI / pcs" { 0 } else { 30 };
            assert_eq!(check.usual, want, "{} usually", check.name);
        }
    }
}

#[test]
fn usual_keeps_to_recent_runs() {
    let (s, _path, _t) = open();
    let mut times: Vec<Timing> = (0..TIMINGS_KEPT as i64)
        .map(|i| Timing {
            repo: "o/r".into(),
            name: WHOLE_PR.into(),
            source: format!("new{i}"),
            seconds: 7,
            at: 1000 + i,
        })
        .collect();
    times.push(Timing {
        repo: "o/r".into(),
        name: WHOLE_PR.into(),
        source: "old".into(),
        seconds: 900,
        at: 1,
    });
    s.add_timings(&times).unwrap();
    assert!(s.timed("o/r") && !s.timed("o/other"), "timed");
    assert_eq!(s.usual("o/r", WHOLE_PR), 7);
}

#[test]
fn a_database_from_before_checks_opens() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let db = rusqlite::Connection::open(&path).unwrap();
    db.execute_batch(&format!(
        "{SCHEMA}INSERT INTO prs (key, host, repo, number, title, url, state, detail, updated, stale) VALUES ('/o/r#1', '', 'o/r', 1, 'T', 'u', 'merged', '', 1, 0);
		INSERT INTO links (key, session, pane) VALUES ('/o/r#1', 's', '%1');"
    ))
    .unwrap();
    drop(db);
    let s = Store::open(&path).unwrap();
    let got = prs(&s);
    assert!(
        got.len() == 1 && got[0].head.is_empty() && got[0].state == "merged",
        "{got:?}"
    );
}

#[test]
fn a_release_is_followed_until_its_run_ends() {
    let (s, _path, _t) = open();
    let mut n = Note {
        repo: "o/r".into(),
        number: 7,
        url: "u7".into(),
        state: "merged".into(),
        updated: 50,
        session: "s".into(),
        head: "h7".into(),
        merge: "m7".into(),
        opened: 100,
        ci_started: 110,
        ci_finished: 400,
        merged: 500,
        release: CHECK_RUNNING.into(),
        release_started: 510,
        checks: vec![build(CHECK_PASSED, 290)],
        ..Note::default()
    };
    s.note(n.clone()).unwrap();
    let got = s.unfinished();
    assert!(
        got.len() == 1 && got[0].note.merge == "m7",
        "a releasing PR isn't followed: {got:?}"
    );
    n.release = CHECK_PASSED.into();
    n.released = 690;
    assert!(s.note(n).unwrap(), "not a change");
    let got = s.unfinished();
    assert!(got.is_empty(), "a released PR is still followed: {got:?}");
    let got = prs(&s).remove(0);
    assert!(
        got.usual_ci == 290
            && got.usual_release == 180
            && got.usual_total == 580
            && got.released == 690,
        "stage times: {got:?}"
    );
    // A tool that didn't read the PR leaves its stages alone.
    s.note(Note {
        repo: "o/r".into(),
        number: 7,
        url: "u7".into(),
        state: "merged".into(),
        updated: 60,
        session: "s".into(),
        ..Note::default()
    })
    .unwrap();
    let got = prs(&s).remove(0);
    assert!(
        got.release == CHECK_PASSED && got.ci_started == 110,
        "lost the stages: {got:?}"
    );
}
