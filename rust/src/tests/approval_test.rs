//! approval_test.go, carried over.

use super::land_test::{handed, landing_store, take};
use super::*;
use crate::api::approval_outcome;
use crate::store::ApprovalRec;
use crate::{
    APPROVAL_APPROVED, APPROVAL_DENIED, APPROVAL_EXPIRED, APPROVAL_GONE, APPROVAL_REVOKED,
    Approval, Decision, Server,
};
use std::sync::Arc;
use strip_protocol::{APPROVAL_AZURE, APPROVAL_BREAK_GLASS, clock_at};

fn now() -> jiff::Zoned {
    jiff::Zoned::now()
}

fn unix() -> i64 {
    jiff::Timestamp::now().as_second()
}

/// AGT-74: a grant a session asked for holds it while pending, through a restart, shows in
/// its held block as the request's post with its link, goes to its window as JSON, and once
/// decided holds nothing and is heard once, in one line.
#[test]
fn an_approval_holds_its_session_until_decided_and_is_heard_once() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let lapses = unix() + 30 * 60;
    let a = Approval {
        kind: APPROVAL_BREAK_GLASS.into(),
        id: "bg1".into(),
        approve_url: "https://auth.romaine.life/break-glass/bg1".into(),
        request_expires_at: lapses,
        reason: "restart *argo*".into(),
        minutes: 60,
    };
    s.add_approval("one", a.clone(), 100).unwrap();
    s.close().unwrap();
    let s = Arc::new(landing_store(&path));
    let server = Server::new(s.clone());

    assert_eq!(s.waiting("one"), "break-glass approval");
    assert_eq!(s.waiting("two"), "", "another session is held");
    let post = server.waiting_on("one", &now());
    for want in [
        "**Break-glass requested**".to_string(),
        r"| reason | restart \*argo\* |".to_string(),
        "| request | [Break-glass for 60 minutes](https://auth.romaine.life/break-glass/bg1) |"
            .to_string(),
        format!("| lapses at | {} |", clock_at(lapses, &now())),
        "| waiting for | Nelson to approve or deny it |".to_string(),
    ] {
        assert!(
            post.contains(&want),
            "the held block lacks {want:?}:\n{post}"
        );
    }
    let sent: Approval = gojson::unmarshal(s.window_approval("one").as_bytes()).unwrap();
    assert_eq!(sent, a, "the window gets");
    let pending = s.pending_approvals();
    assert!(
        pending.len() == 1 && pending[0].session == "one" && pending[0].approval == a,
        "pending {pending:?}"
    );
    assert_eq!(take(&s, "one"), "", "heard while pending");

    let pending_read = Decision {
        status: "pending".into(),
        ..Decision::default()
    };
    assert!(
        !s.decide(&a, pending_read).unwrap(),
        "a pending read decided it"
    );
    let until = unix() + 3600;
    let approved = Decision {
        status: APPROVAL_APPROVED.into(),
        decided_by: "nelson@romaine.life".into(),
        grant_expires_at: until,
    };
    assert!(s.decide(&a, approved).unwrap());
    let denied = Decision {
        status: APPROVAL_DENIED.into(),
        ..Decision::default()
    };
    assert!(
        !s.decide(&a, denied).unwrap(),
        "a decided request was decided again"
    );
    assert_eq!(s.waiting("one"), "", "still held once decided");
    assert_eq!(
        server.waiting_on("one", &now()),
        "",
        "held block once decided"
    );
    assert_eq!(s.window_approval("one"), "", "the window still gets it");
    drop(server);
    let Ok(s) = Arc::try_unwrap(s) else {
        panic!("the server kept the store")
    };
    s.close().unwrap();
    let s = landing_store(&path);
    let want = format!(
        "Break-glass approved by nelson@romaine.life until {}: owner-guard lets this session past while it lasts.",
        clock_at(until, &now())
    );
    assert_eq!(take(&s, "one"), want);
    assert_eq!(take(&s, "one"), "", "heard again");
    assert!(s.lock().approvals.is_empty(), "a heard request was kept");
}

/// What a session hears of each outcome, in one line, with nothing filed again.
#[test]
fn each_outcome_is_one_line() {
    let now = now();
    let lapsed = now.timestamp().as_second() - 60;
    let dec = |status: &str, by: &str| Decision {
        status: status.into(),
        decided_by: by.into(),
        ..Decision::default()
    };
    for (kind, d, want) in [
        (
            APPROVAL_AZURE,
            dec(APPROVAL_APPROVED, "n"),
            "Azure access approved by n: run `romaine-auth azure login` to sign the Azure CLI in."
                .to_string(),
        ),
        (
            APPROVAL_BREAK_GLASS,
            dec(APPROVAL_DENIED, "n"),
            "Break-glass request denied by n.".to_string(),
        ),
        (
            APPROVAL_AZURE,
            dec(APPROVAL_EXPIRED, ""),
            format!(
                "Azure access request lapsed undecided at {}; strip-owner doesn't file it again.",
                clock_at(lapsed, &now)
            ),
        ),
        (
            APPROVAL_BREAK_GLASS,
            dec(APPROVAL_REVOKED, "n"),
            "Break-glass request revoked by n.".to_string(),
        ),
        (
            APPROVAL_BREAK_GLASS,
            dec(APPROVAL_GONE, ""),
            "Break-glass request bg7 ended: auth no longer has it, and strip-owner doesn't file it again."
                .to_string(),
        ),
    ] {
        let status = d.status.clone();
        let rec = ApprovalRec {
            a: Approval {
                kind: kind.into(),
                id: "bg7".into(),
                request_expires_at: lapsed,
                ..Approval::default()
            },
            session: String::new(),
            filed: 0,
            decision: d,
        };
        let got = approval_outcome(&rec, &now);
        assert!(
            got == want && !got.contains('\n'),
            "{kind} {status}: {got:?}, want {want:?}"
        );
    }
}

/// A request beside a PR is one row of the held block's table, linked.
#[test]
fn an_approval_beside_a_pr_is_a_table_row() {
    let t = Temp::new();
    let s = Arc::new(landing_store(&t.join(&["state.db"])));
    let server = Server::new(s.clone());
    handed(&s);
    s.add_approval(
        "one",
        Approval {
            kind: APPROVAL_AZURE.into(),
            id: "az1".into(),
            approve_url: "https://a/az1".into(),
            reason: "r".into(),
            ..Approval::default()
        },
        1,
    )
    .unwrap();
    let got = server.waiting_on("one", &now());
    assert!(
        got.starts_with("**Waiting on 2 things**")
            && got.contains("| [Azure access](https://a/az1) | waiting for Nelson's decision |"),
        "{got}"
    );
}
