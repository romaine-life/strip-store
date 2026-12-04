//! quietland_test.go, carried over. AGT-83: a clean landing wakes nobody. These are a
//! session's PRs, each linking the same work package, as handed over by session one.

use super::land_test::{landing_store, take};
use super::*;
use crate::{
    APPROVAL_APPROVED, APPROVAL_DENIED, Approval, CONTINUE_LINE, Decision, LANDED_KEY, Server,
    TicketRecord,
};
use std::sync::Arc;
use strip_protocol::{APPROVAL_BREAK_GLASS, ContinueRequest, Delivery, Target};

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

/// Has session choose to go on once n lands (ATC-295, SES-465), which holds nothing beyond
/// what it waited on already and wakes nobody now.
fn choose_continue(s: &Store, session: &str, n: &Note) {
    let before = s.waiting(session);
    assert_eq!(s.choose_continue(session, n).unwrap(), CONTINUE_LINE);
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
    assert!(s.continues(n), "the PR doesn't continue");
}

/// A session chooses to continue with no one to approve it, naming a PR it handed over that
/// is still in flight: never one it doesn't own, one strip-owner isn't landing, one that
/// finished, or none (SES-465).
#[test]
fn a_continue_names_a_pr_the_session_has_in_flight() {
    let t = Temp::new();
    let s = Arc::new(landing_store(&t.join(&["state.db"])));
    let server = Server::new(s.clone());
    assert!(
        server
            .dispatch("continue", br#"{"session":"one"}"#)
            .is_err(),
        "a continue naming no PR was taken"
    );
    let (mine, theirs, landed) = (
        handed_pr(&s, "one", 1),
        handed_pr(&s, "two", 2),
        handed_pr(&s, "one", 3),
    );
    deliver_pr(&s, &landed, QUIET_TICKET);
    let unhanded = Note {
        host: "h".into(),
        repo: "o/r".into(),
        number: 4,
        ..Note::default()
    };
    for n in [&theirs, &landed, &unhanded] {
        assert!(
            s.choose_continue("one", n).is_err(),
            "continued on {}",
            n.key()
        );
        assert!(!s.continues(n), "{} continues", n.key());
    }
    let params = gojson::marshal(&ContinueRequest {
        session: "one".into(),
        note: mine.clone(),
    })
    .unwrap();
    let said: String = gojson::unmarshal(&server.dispatch("continue", &params).unwrap()).unwrap();
    assert_eq!(said, CONTINUE_LINE);
    assert!(
        s.continues(&mine) && !s.continues(&theirs),
        "not the PR named alone continues"
    );
    let params = gojson::marshal(&ContinueRequest {
        note: theirs.clone(),
        ..ContinueRequest::default()
    })
    .unwrap();
    assert!(
        server.dispatch("continue", &params).is_err(),
        "a continue with no session was taken"
    );
    assert!(s.lock().approvals.is_empty(), "continuing filed a request");
}

/// A continue a session chose for all its PRs before they were named (ATC-295) is taken,
/// as the store opens, as one on each PR it still has in flight; the table that kept it
/// goes (SES-465).
#[test]
fn a_sessions_continue_kept_from_before_names_its_prs_in_flight() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let (flying, landed, other) = (
        handed_pr(&s, "one", 1),
        handed_pr(&s, "one", 2),
        handed_pr(&s, "two", 3),
    );
    deliver_pr(&s, &landed, QUIET_TICKET);
    s.lock()
        .db
        .execute_batch(
            "CREATE TABLE land_continue (session TEXT PRIMARY KEY); INSERT INTO land_continue (session) VALUES ('one')",
        )
        .unwrap();
    s.close().unwrap();
    let s = landing_store(&path);
    assert!(
        s.continues(&flying) && !s.continues(&landed) && !s.continues(&other),
        "not the session's PR in flight alone continues"
    );
    let n: i64 = s
        .lock()
        .db
        .query_row(
            "SELECT count(*) FROM sqlite_master WHERE name = 'land_continue'",
            [],
            |q| q.get(0),
        )
        .unwrap();
    assert_eq!(n, 0, "the old table stays");
    s.close().unwrap();
    let s = landing_store(&path);
    assert!(s.continues(&flying), "a restart lost the continue");
}

/// A request to continue kept from when Nelson approved them (AGT-83, ATC-267) is taken as
/// the session's choice as the store opens: pending or approved, the session continues on
/// each PR it has in flight (SES-465); refused, it doesn't; and none is followed, held on
/// or told (ATC-295).
#[test]
fn a_continue_request_kept_from_before_is_the_sessions_choice() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let mut prs = std::collections::BTreeMap::new();
    for (i, session) in ["pending", "approved", "denied"].into_iter().enumerate() {
        prs.insert(session, handed_pr(&s, session, i as i64 + 1));
    }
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
        assert_eq!(s.continues(&prs[session]), want, "{session} continues");
    }
    {
        let inner = s.lock();
        assert!(
            inner.approvals.len() == 1 && inner.approvals.contains_key(&bg.key()),
            "kept the wrong requests"
        );
    }
    assert_eq!(s.waiting("pending"), "Break-glass approval");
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

/// A session that continues on PRs is woken once, when those have all landed, with their
/// release records together, not waiting on a PR it didn't name; its window isn't alerted,
/// their work package is left open, and the continue ends with that wake.
#[test]
fn a_continuing_session_is_woken_once_with_every_release_record() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let (first, second, unnamed) = (
        handed_pr(&s, "one", 1),
        handed_pr(&s, "one", 2),
        handed_pr(&s, "one", 4),
    );
    choose_continue(&s, "one", &first);
    choose_continue(&s, "one", &second);
    s.close().unwrap();
    let s = landing_store(&path);
    assert!(
        s.continues(&first) && s.continues(&second) && !s.continues(&unnamed),
        "a restart lost the continues"
    );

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
    assert!(s.told(&tell).unwrap());
    assert!(
        !s.continues(&first) && !s.continues(&second),
        "a continue outlived its wake"
    );
    assert_eq!(take(&s, "one"), "", "heard after the one wake");
    for r in ticket_records(&s) {
        assert!(
            !r.close,
            "a continuing session's work package is closed: {r:?}"
        );
    }

    // The PRs it didn't name land as any other: quietly, their work package closed, the
    // window alerted at the last, however long after (SES-465).
    let third = handed_pr(&s, "one", 3);
    for n in [&unnamed, &third] {
        deliver_pr(&s, n, QUIET_TICKET);
        assert_eq!(take(&s, "one"), "", "woken by a PR it didn't name");
    }
    assert_eq!(s.alert_for(&third), "one");
    for r in ticket_records(&s) {
        assert!(
            !(r.key == unnamed.key() || r.key == third.key()) || r.close,
            "a PR it didn't name left its work package open: {r:?}"
        );
    }
}

/// A PR that closes without landing is told as ever, and the continue on it ends there.
#[test]
fn a_continue_ends_with_its_pr_closing_unlanded() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    let n = handed_pr(&s, "one", 1);
    choose_continue(&s, "one", &n);
    let mut closed = n.clone();
    closed.state = "closed".into();
    closed.session = String::new();
    closed.pane = String::new();
    s.note(closed).unwrap();
    let got = take(&s, "one");
    assert!(got.contains("Closed without landing"), "heard {got:?}");
    assert!(!s.continues(&n), "the continue outlived its PR");
}

/// A PR given to another session leaves its continue behind: that was the giver's choice.
#[test]
fn a_continue_ends_when_its_pr_is_given() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    let n = handed_pr(&s, "one", 1);
    choose_continue(&s, "one", &n);
    s.give(&n, "one", "two").unwrap();
    assert!(!s.continues(&n), "the continue went with the PR");
}

/// A work package's comment is the post Nelson reads, without at-claude's marks or what
/// follows the for-claude line: how each step works and what another program said are the
/// session's (SO-12).
#[test]
fn the_work_package_gets_the_post_alone() {
    let post = "**Release complete**\n\n| | |\n|---|---|\n| upstairspc | tool: failed |\n\n<!-- side-by-side -->\n\n| step | at |\n|---|---|\n| merged | 4:46 PM |\n\n".to_string()
        + strip_protocol::FOR_CLAUDE
        + "\n\n| | |\n|---|---|\n| upstairspc failed | download: HTTP 502 |";
    assert_eq!(
        crate::store::ticket_text(&post),
        "**Release complete**\n\n| | |\n|---|---|\n| upstairspc | tool: failed |\n\n\n| step | at |\n|---|---|\n| merged | 4:46 PM |"
    );
}
