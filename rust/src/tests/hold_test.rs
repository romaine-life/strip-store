//! hold_test.go, carried over.

use super::land_test::landing_store;
use super::*;
use crate::{Server, hold_sentence};
use std::sync::Arc;
use strip_protocol::{
    CHECK_PASSED, CHECK_RUNNING, CHECK_WAITING, Check, HoldRequest, PHASE_CI, PHASE_DELIVERY,
    PHASE_MAIN_CI, PHASE_MERGE,
};

fn hold(session: &str, label: &str) -> HoldRequest {
    HoldRequest {
        session: session.into(),
        label: label.into(),
    }
}

/// AGT-48: a PR handed over is waited on by where it stands: its CI, merge-queue's merge,
/// the run on its merge commit, then the rest of its delivery.
#[test]
fn a_pr_handed_over_is_waited_on_by_its_phase() {
    let check = |state: &str| {
        vec![Check {
            name: "test".into(),
            state: state.into(),
            ..Check::default()
        }]
    };
    let note = |state: &str| Note {
        state: state.into(),
        ..Note::default()
    };
    for (n, want) in [
        (note("CI running"), PHASE_CI),
        (
            Note {
                checks: check(CHECK_RUNNING),
                ..note("APPROVED")
            },
            PHASE_CI,
        ),
        (
            Note {
                checks: check(CHECK_WAITING),
                ..note("awaiting")
            },
            PHASE_CI,
        ),
        (
            Note {
                checks: check(CHECK_PASSED),
                ..note("awaiting")
            },
            PHASE_MERGE,
        ),
        (
            Note {
                queue: "2nd in line, behind #41: its title".into(),
                ..note("APPROVED")
            },
            PHASE_MERGE,
        ),
        (
            Note {
                release: CHECK_RUNNING.into(),
                ..note("merged")
            },
            PHASE_MAIN_CI,
        ),
        (
            Note {
                release: CHECK_WAITING.into(),
                ..note("merged")
            },
            PHASE_MAIN_CI,
        ),
        (
            Note {
                release: CHECK_PASSED.into(),
                ..note("merged")
            },
            PHASE_DELIVERY,
        ),
        (note("merged"), PHASE_DELIVERY),
    ] {
        assert_eq!(n.phase(), want, "{n:?}");
    }
}

/// Hands a PR over from session, which owns it.
fn hand_over_from(s: &Store, session: &str, number: i64, state: &str) -> Note {
    let n = Note {
        host: "h".into(),
        repo: "o/r".into(),
        number,
        title: "t".into(),
        url: "u".into(),
        state: state.into(),
        session: session.into(),
        pane: "%1".into(),
        ..Note::default()
    };
    s.note(n.clone()).unwrap();
    s.hand(&n).unwrap();
    n
}

fn server() -> (Arc<Store>, Arc<Server>, Temp) {
    let t = Temp::new();
    let s = Arc::new(landing_store(&t.join(&["state.db"])));
    let server = Server::new(s.clone());
    (s, server, t)
}

/// ATC-183: what at-claude's held block shows is one PR as its post, one tool's hold as a
/// sentence, and more than one thing as a table of each; a PR with something to fix is
/// none, and @claude-hold stays as it was.
#[test]
fn waiting_on_shows_one_thing_or_a_table_of_each() {
    let (s, server, _t) = server();
    let now = gotime::Time::now().local();
    assert_eq!(
        server.waiting_on("one", &now),
        "",
        "waiting with nothing held"
    );
    let first = hand_over_from(&s, "one", 1, "CI running");
    let got = server.waiting_on("one", &now);
    assert!(
        got.starts_with("**Checks running** · [t](u)\n"),
        "waiting on {got:?}"
    );
    let release = server.hold(hold("one", "wp wait AGT-1"));
    let got = server.waiting_on("one", &now);
    for want in [
        "**Waiting on 2 things**",
        "| [t](u) | checks running |",
        "| Waiting for AGT-1 to close | |",
    ] {
        assert!(
            got.contains(want),
            "a PR and a tool's hold: {got:?} lacks {want:?}"
        );
    }
    assert_eq!(server.waiting("one"), "wp wait AGT-1", "@claude-hold moved");
    release();
    let second = hand_over_from(&s, "one", 2, "awaiting");
    let got = server.waiting_on("one", &now);
    assert!(
        got.starts_with("**Waiting on 2 things**"),
        "two PRs: {got:?}"
    );
    s.trouble(&first, "CI failed: test", "aaaaaaa1").unwrap();
    let got = server.waiting_on("one", &now);
    assert!(
        got.starts_with("**Waiting to merge** · "),
        "a PR with a problem was still waited on: {got:?}"
    );
    assert_eq!(server.waiting("one"), "landing r #2", "@claude-hold moved");
    // A read of the whole PR, as one carrying its head is: it sets the release stage.
    let merged = Note {
        state: "merged".into(),
        head: "bbbbbbb2".into(),
        release: CHECK_RUNNING.into(),
        session: String::new(),
        pane: String::new(),
        ..second
    };
    s.note(merged).unwrap();
    let got = server.waiting_on("one", &now);
    assert!(
        got.starts_with("**Release running** · "),
        "merged and releasing: {got:?}"
    );
    assert_eq!(
        server.waiting_on("other", &now),
        "",
        "another session waits"
    );
}

/// ATC-183: a hold on a PR the records hold (pr land's, or a tool's such as pull-request
/// ready's) is that PR, not a second thing; one on a PR they don't is a sentence naming no
/// tool.
#[test]
fn a_hold_on_a_held_pr_is_that_pr() {
    let (s, server, _t) = server();
    let now = gotime::Time::now().local();
    hand_over_from(&s, "one", 1, "awaiting");
    for label in ["landing r #1", "pull-request ready o/r#1"] {
        let release = server.hold(hold("one", label));
        let got = server.waiting_on("one", &now);
        assert!(
            got.starts_with("**Waiting to merge** · "),
            "{label} counted apart from its PR: {got:?}"
        );
        release();
    }
    let release = server.hold(hold("two", "delivering other #7"));
    assert_eq!(
        server.waiting_on("two", &now),
        "Waiting for other #7 to be delivered",
        "a land hold on a PR the records don't hold"
    );
    let other = server.hold(hold("two", "pull-request watch o/other#8"));
    let got = server.waiting_on("two", &now);
    assert!(
        got.starts_with("**Waiting on 2 things**"),
        "two holds: {got:?}"
    );
    other();
    release();
}

/// ATC-183: no tool's name reaches the held block.
#[test]
fn a_tools_hold_is_said_without_its_name() {
    for (label, want) in [
        ("wp wait AGT-1", "Waiting for AGT-1 to close"),
        (
            "wp wait AGT-1 AGT-2 X-3",
            "Waiting for AGT-1, AGT-2 and X-3 to close",
        ),
        ("pull-request logs", "Following a CI job's log"),
        ("pull-request apply-watch o/r#4", "Waiting for r #4's apply"),
        (
            "pull-request manual-apply o/r#4",
            "Waiting for r #4's manual apply",
        ),
        (
            "pull-request merge-watch o/r#4",
            "Waiting for r #4 to merge",
        ),
        ("pull-request watch o/r#4", "Waiting for r #4's checks"),
        ("pull-request ready o/r#4", "Waiting for r #4 to be ready"),
        ("landing r #4", "Waiting for r #4 to land"),
    ] {
        assert_eq!(hold_sentence(label), want, "{label}");
    }
}
