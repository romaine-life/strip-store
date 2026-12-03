//! land_test.go, carried over.

use super::*;
use crate::{Hooks, Server};
use std::sync::{Arc, Mutex};
use strip_protocol::{Delivery, Target};

pub(crate) fn landing_store(path: &str) -> Store {
    Store::open(path).unwrap()
}

/// A session's window taking what it hasn't heard, "" for nothing.
pub(crate) fn take(s: &Store, session: &str) -> String {
    let Some(tell) = s.next(session).unwrap() else {
        return String::new();
    };
    assert!(s.told(&tell).unwrap(), "not told: {tell:?}");
    tell.text
}

pub(crate) fn handed(s: &Store) -> Note {
    let n = Note {
        host: "h".into(),
        repo: "o/r".into(),
        number: 1,
        title: "t".into(),
        url: "u".into(),
        state: "CI running".into(),
        session: "one".into(),
        pane: "%1".into(),
        ..Note::default()
    };
    s.note(n.clone()).unwrap();
    s.hand(&n).unwrap();
    n
}

pub(crate) fn delivered(repo: &str) -> Delivery {
    Delivery {
        done: true,
        targets: vec![Target {
            repo: repo.into(),
            tag: "v1.0.1".into(),
            released: true,
            followed: true,
            done: true,
            ..Target::default()
        }],
        ..Delivery::default()
    }
}

fn exec(s: &Store, q: &str) {
    s.lock().db.execute_batch(q).unwrap();
}

#[test]
fn a_problem_is_told_once_and_a_new_one_is_told() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    let n = handed(&s);
    assert_eq!(take(&s, "one"), "");
    assert!(s.trouble(&n, "failed on abc", "abc").unwrap());
    assert_eq!(take(&s, "one"), "failed on abc");
    assert_eq!(take(&s, "one"), "", "told twice");
    assert!(
        !s.trouble(&n, "failed on abc", "abc").unwrap(),
        "the same problem was news"
    );
    assert!(
        s.trouble(&n, "failed on def", "def").unwrap(),
        "a fix that failed was no news"
    );
    assert_eq!(take(&s, "one"), "failed on def");
}

// A clean landing wakes nobody (AGT-83).
#[test]
fn another_session_hears_nothing_and_a_delivered_pr_wakes_nobody() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    let mut n = handed(&s);
    s.trouble(&n, "failed", "abc").unwrap();
    assert_eq!(take(&s, "two"), "");
    (n.state, n.session, n.pane) = ("merged".into(), String::new(), String::new());
    s.note(n.clone()).unwrap();
    assert_eq!(take(&s, "one"), "", "a merged PR on its way was told");
    assert!(!s.landing(&n), "a merged PR is still landing");
    let prs = s.conversation("c", "one").prs.unwrap();
    assert!(prs.len() == 1 && !prs[0].delivered, "{prs:?}");
    assert!(s.deliver(&n, delivered(&n.repo), "").unwrap());
    assert_eq!(take(&s, "one"), "", "a clean landing woke the session");
    let prs = s.conversation("c", "one").prs.unwrap();
    assert!(prs.len() == 1 && prs[0].delivered, "{prs:?}");
}

#[test]
fn landing_survives_a_restart_and_a_read_of_the_pr() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let mut n = handed(&s);
    s.trouble(&n, "failed", "abc").unwrap();
    take(&s, "one");
    (n.detail, n.session, n.pane) = ("1 check(s) failed".into(), String::new(), String::new());
    s.note(n.clone()).unwrap();
    assert!(s.landing(&n), "a read dropped the mark");
    s.close().unwrap();
    let again = landing_store(&path);
    assert!(again.landing(&n), "a restart dropped the mark");
    assert_eq!(take(&again, "one"), "", "a problem already told came back");
}

#[test]
fn a_problems_head_is_kept_and_a_push_past_it_makes_it_moot() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let n = handed(&s);
    s.trouble(&n, "failed on abc", "abc").unwrap();
    s.close().unwrap();
    let s = landing_store(&path);
    let p = s.problems("one");
    assert!(p.len() == 1 && p[0].head == "abc", "{p:?}");
    assert!(s.problems("two").is_empty());
    assert!(!s.moot(&n, "abc").unwrap(), "moot on its own head");
    assert!(s.moot(&n, "def").unwrap(), "not moot past its head");
    assert_eq!(take(&s, "one"), "", "a moot problem was told");
    assert!(
        s.front(&n),
        "a PR whose problem is moot didn't take its place"
    );
}

#[test]
fn an_older_database_gains_the_problems_head() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let n = handed(&s);
    exec(&s, "ALTER TABLE landing DROP COLUMN problem_head");
    exec(&s, "UPDATE landing SET problem = 'failed'");
    s.close().unwrap();
    let s = landing_store(&path);
    assert!(s.problems("one").is_empty(), "an old problem has a head");
    assert!(
        !s.moot(&n, "def").unwrap(),
        "an old problem with no head was made moot"
    );
    assert!(!s.front(&n), "an old problem was lost");
}

#[test]
fn a_hand_over_is_read_at_once() {
    let t = Temp::new();
    let s = Arc::new(landing_store(&t.join(&["state.db"])));
    let n = Note {
        host: "h".into(),
        repo: "o/r".into(),
        number: 1,
        title: "t".into(),
        url: "u".into(),
        state: "merged".into(),
        ..Note::default()
    };
    s.note(n.clone()).unwrap();
    let read = Arc::new(Mutex::new(Vec::new()));
    let r2 = read.clone();
    let server = Server::with_hooks(
        s.clone(),
        Hooks {
            handed: Arc::new(move |h: Note| r2.lock().unwrap().push(h.key())),
            ..Hooks::default()
        },
    );
    let params = gojson::marshal(&Note {
        host: n.host.clone(),
        repo: n.repo.clone(),
        number: n.number,
        ..Note::default()
    })
    .unwrap();
    server.dispatch("land", &params).unwrap();
    let read = read.lock().unwrap();
    assert!(
        read.len() == 1 && read[0] == n.key() && s.is_delivering(&n),
        "{read:?}"
    );
}

// AGENT-241, AGT-37: hearing a PR's problem or delivery is its owner's alone.
#[test]
fn only_the_owner_hears_a_prs_problem_and_nobody_its_delivery() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let mut n = handed(&s);
    let mut read = n.clone();
    (read.session, read.pane) = ("two".into(), "%2".into());
    s.note(read.clone()).unwrap();
    s.hand(&read).unwrap();
    assert_eq!(s.owner(&n), "one");
    s.trouble(&n, "failed", "abc").unwrap();
    assert_eq!(take(&s, "two"), "", "a reader heard the problem");
    assert!(s.problems("two").is_empty());
    assert_eq!(take(&s, "one"), "failed");
    (n.state, n.session, n.pane) = ("merged".into(), String::new(), String::new());
    s.note(n.clone()).unwrap();
    assert_eq!(s.waiting("two"), "", "a reader waits");
    s.deliver(&n, delivered(&n.repo), "").unwrap();
    let mut late = read.clone();
    (late.session, late.pane, late.state) = ("three".into(), "%3".into(), "merged".into());
    s.note(late).unwrap();
    s.close().unwrap();
    let s = landing_store(&path);
    assert_eq!(s.alert_for(&n), "one");
    for session in ["one", "two", "three"] {
        assert_eq!(take(&s, session), "", "{session} heard");
    }
}

// AGT-37: the owner gives a PR to another session, or frees it.
#[test]
fn the_owner_gives_a_pr_away_or_frees_it() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let n = handed(&s);
    s.trouble(&n, "failed", "abc").unwrap();
    let e = s.give(&n, "two", "three").unwrap_err();
    assert!(e.0.contains("session one owns"), "{e}");
    s.give(&n, "one", "two").unwrap();
    assert_eq!(take(&s, "one"), "");
    assert_eq!(take(&s, "two"), "failed");
    assert_eq!(s.conversation("c", "two").prs.map_or(0, |p| p.len()), 1);
    s.give(&n, "two", "").unwrap();
    s.close().unwrap();
    let s = landing_store(&path);
    assert_eq!(s.owner(&n), "");
    let e = s.give(&n, "two", "three").unwrap_err();
    assert!(e.0.contains("nobody owns"), "{e}");
    let mut next = n.clone();
    (next.session, next.pane) = ("four".into(), "%4".into());
    s.note(next.clone()).unwrap();
    s.hand(&next).unwrap();
    assert_eq!(s.owner(&n), "four");
}

// AGT-37: the session that opened a PR and left it open owns it, whoever hands it over.
#[test]
fn the_session_that_opened_a_pr_owns_it() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    let n = Note {
        host: "h".into(),
        repo: "o/r".into(),
        number: 1,
        title: "t".into(),
        url: "u".into(),
        state: "awaiting".into(),
        session: "opener".into(),
        pane: "%1".into(),
        ..Note::default()
    };
    s.note(n.clone()).unwrap();
    s.own(&n, "opener").unwrap();
    let mut other = n.clone();
    (other.session, other.pane) = ("other".into(), "%2".into());
    s.note(other.clone()).unwrap();
    s.hand(&other).unwrap();
    s.own(&other, "other").unwrap();
    assert_eq!(s.owner(&n), "opener");
    assert_eq!(s.waiting("opener"), "landing r #1");
}

// AGT-37: a database from before owners gives each PR handed over the session its history
// says handed it over, or its one linked session.
#[test]
fn an_older_database_gives_each_pr_its_handing_session() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let n = handed(&s);
    s.note(Note {
        detail: "handed over".into(),
        ..n.clone()
    })
    .unwrap();
    let mut read = n.clone();
    (read.session, read.pane) = ("two".into(), "%2".into());
    s.note(read).unwrap();
    let only = Note {
        number: 2,
        url: "u2".into(),
        session: "solo".into(),
        pane: "%3".into(),
        ..n.clone()
    };
    s.note(only.clone()).unwrap();
    s.hand(&only).unwrap();
    exec(&s, "DROP TABLE land_owner");
    s.close().unwrap();
    let s = landing_store(&path);
    assert_eq!(s.owner(&n), "one");
    assert_eq!(s.owner(&only), "solo");
}

#[test]
fn an_older_databases_told_flag_counts_for_every_linked_session() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let n = handed(&s);
    let mut read = n.clone();
    (read.session, read.pane) = ("two".into(), "%2".into());
    s.note(read).unwrap();
    for q in [
        "DROP TABLE land_told",
        "ALTER TABLE landing ADD COLUMN told INTEGER NOT NULL DEFAULT 0",
        "UPDATE landing SET problem = 'failed', problem_head = 'abc', told = 1",
    ] {
        exec(&s, q);
    }
    s.close().unwrap();
    let s = landing_store(&path);
    for session in ["one", "two"] {
        assert_eq!(
            take(&s, session),
            "",
            "{session} heard an old problem again"
        );
    }
    let told: i64 = s
        .lock()
        .db
        .query_row(
            "SELECT COUNT(*) FROM pragma_table_info('landing') WHERE name = 'told'",
            [],
            |r| r.get(0),
        )
        .unwrap();
    assert_eq!(told, 0, "the old told column is still there");
}

// A session landing several PRs at once waits on the first it handed over.
#[test]
fn a_session_landing_several_prs_names_the_first_handed_over() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    let mut notes = Vec::new();
    for (i, repo) in ["o/a", "o/b", "o/c"].iter().enumerate() {
        let n = Note {
            host: "h".into(),
            repo: repo.to_string(),
            number: i as i64 + 1,
            title: "t".into(),
            url: "u".into(),
            state: "CI running".into(),
            session: "one".into(),
            pane: "%1".into(),
            ..Note::default()
        };
        s.note(n.clone()).unwrap();
        s.hand(&n).unwrap();
        notes.push(n);
    }
    for _ in 0..50 {
        assert_eq!(s.waiting("one"), "landing a #1");
    }
    let mut first = notes[0].clone();
    (first.state, first.session, first.pane) = ("closed".into(), String::new(), String::new());
    s.note(first).unwrap();
    for _ in 0..50 {
        assert_eq!(s.waiting("one"), "landing b #2");
    }
}
