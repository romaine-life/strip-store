//! quietland_test.go, carried over. AGT-83: a clean landing wakes nobody. These are a
//! session's PRs, each linking the same work package, as handed over by session one.

use super::land_test::{landing_store, take};
use super::*;
use crate::{
    APPROVAL_APPROVED, APPROVAL_DENIED, Approval, CONTINUE_LINE, Decision, LANDED_KEY, LANDED_NEXT,
    Server, TicketRecord,
};
use std::sync::Arc;
use strip_protocol::{APPROVAL_BREAK_GLASS, Delivery, FOR_CLAUDE, Target};

const QUIET_TICKET: &str = "https://openproject.home.romaine.life/wp/AGT-83";

/// Hands over PR number for session.
fn handed_pr(s: &Store, session: &str, number: i64) -> Note {
    let n = Note {
        host: "h".into(),
        repo: "o/r".into(),
        number,
        title: format!("t{number}"),
        url: format!("u{number}"),
        state: "CI running".into(),
        session: session.into(),
        pane: "%1".into(),
        ..Note::default()
    };
    s.note(n.clone()).unwrap();
    s.hand(&n).unwrap();
    n
}

/// Merges n and has its delivery done, linking ticket.
fn deliver_pr(s: &Store, n: &Note, ticket: &str) {
    let mut merged = n.clone();
    merged.state = "merged".into();
    merged.session = String::new();
    merged.pane = String::new();
    s.note(merged.clone()).unwrap();
    let done = Delivery {
        done: true,
        ticket: ticket.into(),
        targets: vec![Target {
            repo: n.repo.clone(),
            tag: format!("v1.0.{}", n.number),
            released: true,
            followed: true,
            done: true,
            ..Target::default()
        }],
        ..Delivery::default()
    };
    assert!(s.deliver(&merged, done, "").unwrap(), "no news");
}

/// Has session choose to go on after its PRs land (ATC-295), which holds nothing beyond
/// what it waited on already and wakes nobody now.
fn choose_continue(s: &Store, session: &str) {
    let before = s.waiting(session);
    s.choose_continue(session).unwrap();
    assert_eq!(
        s.waiting(session),
        before,
        "held after choosing to continue"
    );
    assert_eq!(
        take(s, session),
        "",
        "choosing to continue woke the session"
    );
    assert!(s.continues(session), "the session doesn't continue");
}

/// A session chooses to continue with no one to approve it, and hears what it will get:
/// said as it stands, with a PR in flight or none yet (ATC-295).
#[test]
fn continuing_says_what_the_session_will_hear() {
    let t = Temp::new();
    let s = Arc::new(landing_store(&t.join(&["state.db"])));
    let server = Server::new(s.clone());
    let said = server
        .dispatch("continue", br#"{"session":"one"}"#)
        .unwrap();
    let said: String = gojson::unmarshal(&said).unwrap();
    assert_eq!(
        said,
        format!("This session has no PR in flight: {CONTINUE_LINE}")
    );
    handed_pr(&s, "two", 1);
    assert_eq!(s.choose_continue("two").unwrap(), CONTINUE_LINE);
    assert!(
        s.continues("one") && s.continues("two"),
        "a session that chose to continue doesn't"
    );
    assert!(
        server.dispatch("continue", b"{}").is_err(),
        "a continue with no session was taken"
    );
    assert!(s.lock().approvals.is_empty(), "continuing filed a request");
}

/// A request to continue kept from when Nelson approved them (AGT-83, ATC-267) is taken as
/// the session's choice as the store opens: pending or approved, the session continues;
/// refused, it doesn't; and none is followed, held on or told (ATC-295).
#[test]
fn a_continue_request_kept_from_before_is_the_sessions_choice() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    for (i, (session, status)) in [
        ("pending", ""),
        ("approved", APPROVAL_APPROVED),
        ("denied", APPROVAL_DENIED),
    ]
    .into_iter()
    .enumerate()
    {
        let a = Approval {
            kind: "continue".into(),
            id: format!("ct{session}"),
            reason: "why".into(),
            ..Approval::default()
        };
        s.add_approval(session, a.clone(), i as i64).unwrap();
        if !status.is_empty() {
            let d = Decision {
                status: status.into(),
                ..Decision::default()
            };
            s.decide(&a, d).unwrap();
        }
    }
    let bg = Approval {
        kind: APPROVAL_BREAK_GLASS.into(),
        id: "bg9".into(),
        reason: "r".into(),
        ..Approval::default()
    };
    s.add_approval("pending", bg.clone(), 9).unwrap();
    s.close().unwrap();
    let s = landing_store(&path);
    for (session, want) in [("pending", true), ("approved", true), ("denied", false)] {
        assert_eq!(s.continues(session), want, "{session} continues");
    }
    {
        let inner = s.lock();
        assert!(
            inner.approvals.len() == 1 && inner.approvals.contains_key(&bg.key()),
            "kept the wrong requests"
        );
    }
    assert_eq!(s.waiting("pending"), "break-glass approval");
    assert_eq!(take(&s, "denied"), "", "a refused request was told");
}

fn ticket_records(s: &Store) -> Vec<TicketRecord> {
    s.ticket_records().unwrap()
}

/// A session's PRs land without waking it; its window is alerted once, when its last PR in
/// flight is delivered, and each release record is kept for the work package, to close it.
#[test]
fn a_clean_landing_wakes_nobody_and_alerts_once_at_the_last() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let (first, second) = (handed_pr(&s, "one", 1), handed_pr(&s, "one", 2));
    assert_eq!(s.waiting("one"), "landing r #1", "held while its PRs land");

    deliver_pr(&s, &first, QUIET_TICKET);
    assert_eq!(take(&s, "one"), "", "a clean landing woke the session");
    assert_eq!(s.alert_for(&first), "", "alerted with another PR in flight");
    // Each clean landing's release record shows in its window, the first too (SES-360).
    let (session, post) = s.show_for(&first);
    assert!(
        session == "one"
            && post.starts_with("**Release complete**")
            && post.contains(&format!("| ticket | [AGT-83]({QUIET_TICKET}) |")),
        "the first landing shows {post:?} in {session:?}'s window"
    );
    assert_eq!(
        s.waiting("one"),
        "landing r #2",
        "held with its second PR in flight"
    );

    deliver_pr(&s, &second, QUIET_TICKET);
    assert_eq!(take(&s, "one"), "", "the last landing woke the session");
    assert_eq!(
        s.alert_for(&second),
        "one",
        "the last landing alerted another"
    );
    assert_eq!(
        s.alert_for(&first),
        "one",
        "the first PR, delivered, names another once none is in flight"
    );
    assert_eq!(s.waiting("one"), "", "held with every PR landed");

    let all = ticket_records(&s);
    assert_eq!(all.len(), 2, "records {all:?}");
    for r in &all {
        assert!(
            r.ticket == QUIET_TICKET && r.id() == "AGT-83" && r.close && !r.commented,
            "record {r:?}"
        );
        assert!(
            r.text.starts_with("**Release complete**")
                && !r.text.contains("<!--")
                && r.text
                    .contains(&format!("| ticket | [AGT-83]({QUIET_TICKET}) |")),
            "the work package's comment is {:?}",
            r.text
        );
    }

    // A restart keeps what is left to write, and what it wrote.
    s.ticket_commented(&first.key()).unwrap();
    s.ticket_recorded(&second.key()).unwrap();
    s.close().unwrap();
    let s = landing_store(&path);
    let all = ticket_records(&s);
    assert!(
        all.len() == 1 && all[0].key == first.key() && all[0].commented,
        "after a restart, records {all:?}"
    );
    assert_eq!(take(&s, "one"), "", "a restart told the landing");
}

/// A PR closed without landing still wakes its session, and alerts nobody; a PR linking no
/// work package keeps no record.
#[test]
fn a_pr_closed_without_landing_still_wakes() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    let (closed, landed) = (handed_pr(&s, "one", 1), handed_pr(&s, "one", 2));
    deliver_pr(&s, &landed, "");
    let mut gone = closed.clone();
    gone.state = "closed".into();
    gone.session = String::new();
    gone.pane = String::new();
    s.note(gone).unwrap();
    let got = take(&s, "one");
    assert!(
        got.starts_with("**Closed without landing**"),
        "heard {got:?}"
    );
    assert_eq!(take(&s, "one"), "", "heard after the close");
    assert!(
        !s.quiet(&closed.key()) && s.quiet(&landed.key()),
        "a close is told under its own key, and a landing under none"
    );
    assert_eq!(s.alert_for(&closed), "", "a close alerted");
    assert_eq!(
        s.show_for(&closed),
        (String::new(), String::new()),
        "a close shows"
    );
    assert_eq!(
        s.show_for(&landed).0,
        "one",
        "a landing linking no work package shows in another window"
    );
    let all = ticket_records(&s);
    assert!(
        all.is_empty(),
        "records {all:?} for a PR linking no work package"
    );
}

/// A session that continues is woken once, when its PRs have all landed, with every release
/// record together; its window isn't alerted, its work package is left open, and the
/// continue ends with that wake.
#[test]
fn a_continuing_session_is_woken_once_with_every_release_record() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    choose_continue(&s, "one");
    let (first, second) = (handed_pr(&s, "one", 1), handed_pr(&s, "one", 2));
    s.close().unwrap();
    let s = landing_store(&path);
    assert!(s.continues("one"), "a restart lost the continue");

    deliver_pr(&s, &second, QUIET_TICKET);
    assert_eq!(take(&s, "one"), "", "woken while a PR is in flight");
    deliver_pr(&s, &first, QUIET_TICKET);
    assert_eq!(
        s.alert_for(&first),
        "",
        "a continuing session's window was alerted"
    );
    assert_eq!(
        s.show_for(&first),
        (String::new(), String::new()),
        "a continuing session's window shows its post; its wake tells it"
    );
    let tell = s.next("one").unwrap().expect("no wake");
    assert_eq!(tell.key(), LANDED_KEY, "{tell:?}");
    let posts: Vec<&str> = tell.text.split("\n\n**Release complete**").collect();
    assert!(
        posts.len() == 2
            && posts[0].starts_with("**Release complete**")
            && posts[0].contains("v1.0.1")
            && posts[1].contains("v1.0.2"),
        "not both records, first handed over first: {:?}",
        tell.text
    );
    assert!(
        posts[0].contains("| continues |") && posts[1].contains("| continues |"),
        "a record doesn't say the session continues: {:?}",
        tell.text
    );
    // Nelson sees both records, above the one for-claude line; the session alone reads
    // that he has them, and what it does next (SES-465).
    let (shown, claude) = tell
        .text
        .split_once(FOR_CLAUDE)
        .expect("no for-claude line");
    assert!(
        shown.matches("**Release complete**").count() == 2
            && !claude.contains("**Release complete**")
            && claude.ends_with(&format!("| next | {LANDED_NEXT} |")),
        "not both records above the session's rows, ending with what it does next: {:?}",
        tell.text
    );
    assert!(s.told(&tell).unwrap());
    assert!(!s.continues("one"), "the continue outlived its wake");
    assert_eq!(take(&s, "one"), "", "heard after the one wake");
    for r in ticket_records(&s) {
        assert!(
            !r.close,
            "a continuing session's work package is closed: {r:?}"
        );
    }

    // Its next PR lands as any other: quietly, alerting its window.
    let third = handed_pr(&s, "one", 3);
    deliver_pr(&s, &third, QUIET_TICKET);
    assert_eq!(take(&s, "one"), "", "woken after the continue ended");
    assert_eq!(s.alert_for(&third), "one");
}

/// Choosing to continue after a PR landed doesn't bring that landing back.
#[test]
fn continuing_later_doesnt_replay_a_landing() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    deliver_pr(&s, &handed_pr(&s, "one", 1), QUIET_TICKET);
    choose_continue(&s, "one");
    assert_eq!(
        take(&s, "one"),
        "",
        "heard of a landing from before the continue"
    );
    deliver_pr(&s, &handed_pr(&s, "one", 2), QUIET_TICKET);
    let got = take(&s, "one");
    assert!(
        got.contains("v1.0.2") && !got.contains("v1.0.1"),
        "heard {got:?}"
    );
}
