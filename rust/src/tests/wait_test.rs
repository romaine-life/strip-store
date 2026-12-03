//! wait_test.go, carried over.

use super::land_test::{handed, landing_store, take};
use super::*;
use crate::Server;
use std::sync::Arc;
use strip_protocol::{Delivery, Target, new_notice};

fn release(repo: &str, tag: &str, url: &str) -> Delivery {
    Delivery {
        done: true,
        targets: vec![Target {
            repo: repo.into(),
            tag: tag.into(),
            release_url: url.into(),
            released: true,
            followed: true,
            done: true,
            ..Target::default()
        }],
        ..Delivery::default()
    }
}

fn merged(n: &Note) -> Note {
    let mut m = n.clone();
    m.state = "merged".into();
    m.session = String::new();
    m.pane = String::new();
    m
}

/// AGT-59: a session waiting on another session's PR is held while it lands and is
/// delivered, hears a stall once and its delivery once, each as a remote wait of its own,
/// while the owner hears what it always heard and a session that didn't opt in hears
/// nothing.
#[test]
fn a_remote_wait_hears_its_own_notice_and_the_owner_hears_its_own() {
    let t = Temp::new();
    let s = Arc::new(landing_store(&t.join(&["state.db"])));
    let server = Server::new(s.clone());
    let n = handed(&s);
    s.wait(&n, "two").unwrap();
    assert_eq!(
        s.waiting("two"),
        "remote wait on r #1",
        "the waiter is held on"
    );
    assert_eq!(s.waiting("one"), "landing r #1", "the owner's hold moved");
    let got = server.waiting_on("two", &gotime::Time::now().local());
    assert!(
        got.starts_with("**Remote wait · Checks running** · [t](u)\n"),
        "the waiter's held block: {got:?}"
    );
    let prs = s.conversation("c", "two").prs.unwrap_or_default();
    assert!(
        prs.len() == 1 && prs[0].key() == n.key(),
        "the waiter's strip doesn't show the PR: {prs:?}"
    );
    for session in ["two", "three"] {
        assert_eq!(
            take(&s, session),
            "",
            "{session} heard of a PR still landing"
        );
    }
    assert_eq!(
        s.waiting("three"),
        "",
        "a session that didn't opt in is held"
    );

    let problem = new_notice("Merge stopped", &n.title, &n.url)
        .text("commit", "abc")
        .to_string();
    s.trouble(&n, &problem, "abc").unwrap();
    assert_eq!(take(&s, "one"), problem, "the owner heard");
    let stalled = take(&s, "two");
    for want in [
        "**Remote wait stalled: t**",
        "| PR | [t](u) |",
        "| owner | session `one` |",
        "| stalled on | Merge stopped |",
        "| waiting for | its owner's fix |",
    ] {
        assert!(
            stalled.contains(want),
            "the stall {stalled:?} lacks {want:?}"
        );
    }
    assert_eq!(take(&s, "two"), "", "the stall was told twice");
    assert_eq!(s.waiting("two"), "", "a stalled remote wait holds");
    s.moot(&n, "def").unwrap();
    assert_eq!(
        s.waiting("two"),
        "remote wait on r #1",
        "the fix didn't hold the waiter again"
    );

    let merged = merged(&n);
    s.note(merged.clone()).unwrap();
    assert_eq!(
        s.waiting("two"),
        "remote wait on r #1",
        "the waiter isn't held through the delivery"
    );
    let done = release(&n.repo, "v1.0.1", "https://h/o/r/releases/tag/v1.0.1");
    s.deliver(&merged, done, "").unwrap();
    assert_eq!(take(&s, "one"), "", "a clean landing woke the owner");
    let over = take(&s, "two");
    assert!(
        over.starts_with("**Remote wait over: t is live**\n") && !over.contains("Release complete"),
        "the waiter heard {over:?}"
    );
    for want in [
        "| PR | [t](u) |",
        "| owner | session `one` |",
        "| release | r [v1.0.1](https://h/o/r/releases/tag/v1.0.1) |",
    ] {
        assert!(over.contains(want), "{over:?} lacks {want:?}");
    }
    for session in ["one", "two", "three"] {
        assert_eq!(
            take(&s, session),
            "",
            "{session} heard after the delivery was told"
        );
        assert_eq!(s.waiting(session), "", "{session} is still held");
    }
}

/// A PR already delivered answers a remote wait at once, and the owner hears nothing again.
#[test]
fn a_remote_wait_on_a_delivered_pr_is_told_at_once() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    let n = merged(&handed(&s));
    s.note(n.clone()).unwrap();
    s.deliver(&n, release(&n.repo, "v2.0.0", ""), "").unwrap();
    take(&s, "one");
    s.wait(&n, "two").unwrap();
    assert!(
        s.remote_over(&n, "two"),
        "a delivered PR's remote wait isn't over"
    );
    assert_eq!(s.waiting("two"), "", "held on a delivered PR");
    let got = take(&s, "two");
    assert!(
        got.starts_with("**Remote wait over: t is live**")
            && got.contains("| release | r v2.0.0 |"),
        "{got:?}"
    );
    assert_eq!(take(&s, "one"), "", "the owner heard its delivery again");
}

/// An open PR nobody handed over is waited on through its merge, which is followed from
/// then on with no owner, across a restart; the PR's owner can't wait on it, and closed it
/// ends the wait.
#[test]
fn a_remote_wait_on_an_open_pr_is_followed_once_merged() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let pr = |number: i64, title: &str, url: &str| Note {
        host: "h".into(),
        repo: "o/r".into(),
        number,
        title: title.into(),
        url: url.into(),
        state: "awaiting".into(),
        session: "one".into(),
        pane: "%1".into(),
        ..Note::default()
    };
    let n = pr(3, "t", "u3");
    s.note(n.clone()).unwrap();
    assert!(s.wait(&n, "").is_err(), "a wait with no session was taken");
    let unknown = Note {
        host: "h".into(),
        repo: "o/r".into(),
        number: 4,
        ..Note::default()
    };
    assert!(
        s.wait(&unknown, "two").is_err(),
        "a wait on a PR not recorded was taken"
    );
    s.wait(&n, "two").unwrap();
    let following = s.follow_waited(&n).unwrap();
    assert!(!following && !s.landing(&n), "an open PR was handed over");
    s.close().unwrap();
    let s = landing_store(&path);
    assert_eq!(
        s.waiting("two"),
        "remote wait on r #3",
        "the wait didn't survive a restart"
    );
    let m = merged(&n);
    s.note(m.clone()).unwrap();
    assert!(
        s.follow_waited(&m).unwrap(),
        "a merged PR waited on isn't followed"
    );
    assert_eq!(s.owner(&m), "", "following it gave it an owner");
    assert_eq!(s.waiting("two"), "remote wait on r #3");

    let mut closed = pr(5, "c", "u5");
    s.note(closed.clone()).unwrap();
    s.own(&closed, "one").unwrap();
    assert!(
        s.wait(&closed, "one").is_err(),
        "the owner waited on its own PR"
    );
    s.wait(&closed, "two").unwrap();
    closed.state = "closed".into();
    closed.session = String::new();
    closed.pane = String::new();
    s.note(closed).unwrap();
    let got = take(&s, "two");
    assert!(
        got.starts_with("**Remote wait over: c closed without landing**"),
        "{got:?}"
    );
}
