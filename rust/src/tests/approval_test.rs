//! approval_test.go, carried over.

use super::land_test::{handed, landing_store, take};
use super::*;
use crate::api::grant_outcome;
use crate::store::ApprovalRec;
use crate::{
    APPROVAL_APPROVED, APPROVAL_DENIED, APPROVAL_EXPIRED, APPROVAL_GONE, APPROVAL_REVOKED,
    Approval, Decision, Server,
};
use std::sync::Arc;
use strip_protocol::{APPROVAL_AZURE, APPROVAL_BREAK_GLASS, clock_at};

fn now() -> gotime::Time {
    gotime::Time::now().local()
}

fn unix() -> i64 {
    gotime::Time::now().unix_secs()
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
        scope: String::new(),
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

    assert_eq!(s.waiting("one"), "Break-glass approval");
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
        "**Break-glass approved**\n\n| | |\n|---|---|\n| until | {} |\n| reason | restart \\*argo\\* |\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| grant | owner-guard lets this session past while it lasts |",
        clock_at(until, &now())
    );
    let got = take(&s, "one");
    assert_eq!(got, want);
    assert!(
        !got.contains("bg1") && !got.contains("nelson"),
        "the request id or who decided: {got:?}"
    );
    assert_eq!(take(&s, "one"), "", "heard again");
    assert!(s.lock().approvals.is_empty(), "a heard request was kept");
}

/// What a session hears of each outcome: the grant and its decision as a notice Nelson reads,
/// with no request id and not who decided (SO-12), and nothing filed again.
#[test]
fn each_outcome_is_a_notice_in_its_own_words() {
    let now = now();
    let lapsed = now.unix_secs() - 60;
    let dec = |status: &str, by: &str| Decision {
        status: status.into(),
        decided_by: by.into(),
        ..Decision::default()
    };
    for (kind, d, want) in [
        (
            APPROVAL_AZURE,
            dec(APPROVAL_APPROVED, "nelson@romaine.life"),
            "**Azure access approved**\n\n| | |\n|---|---|\n| reason | restart argo |\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| next | `romaine-auth azure login` signs the Azure CLI in |"
                .to_string(),
        ),
        (
            APPROVAL_BREAK_GLASS,
            dec(APPROVAL_DENIED, "nelson@romaine.life"),
            "**Break-glass denied**\n\n| | |\n|---|---|\n| reason | restart argo |\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| again | strip-owner doesn't file it again |".to_string(),
        ),
        (
            APPROVAL_AZURE,
            dec(APPROVAL_EXPIRED, ""),
            format!(
                "**Azure access request lapsed**\n\n| | |\n|---|---|\n| lapsed at | {} |\n| reason | restart argo |\n| decision | none, it lapsed undecided |\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| again | strip-owner doesn't file it again |",
                clock_at(lapsed, &now)
            ),
        ),
        (
            APPROVAL_BREAK_GLASS,
            dec(APPROVAL_REVOKED, "nelson@romaine.life"),
            "**Break-glass revoked**\n\n| | |\n|---|---|\n| reason | restart argo |\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| again | strip-owner doesn't file it again |".to_string(),
        ),
        (
            APPROVAL_BREAK_GLASS,
            dec(APPROVAL_GONE, ""),
            "**Break-glass request gone**\n\n| | |\n|---|---|\n| reason | restart argo |\n| decision | none, auth no longer has the request |\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| again | strip-owner doesn't file it again |"
                .to_string(),
        ),
        (
            APPROVAL_BREAK_GLASS,
            dec("withdrawn", ""),
            "**Break-glass request ended**\n\n| | |\n|---|---|\n| reason | restart argo |\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| auth said | withdrawn |\n| again | strip-owner doesn't file it again |"
                .to_string(),
        ),
    ] {
        let status = d.status.clone();
        let rec = ApprovalRec {
            a: Approval {
                kind: kind.into(),
                id: "bg_oUSwlTHg_8xnEpqE".into(),
                reason: "restart argo".into(),
                request_expires_at: lapsed,
                ..Approval::default()
            },
            session: String::new(),
            filed: 0,
            decision: d,
        };
        let got = grant_outcome(&rec, &now);
        assert!(got == want, "{kind} {status}: {got:?}, want {want:?}");
    }
    // With no reason kept, a denial is its heading alone.
    let bare = ApprovalRec {
        a: Approval {
            kind: APPROVAL_AZURE.into(),
            ..Approval::default()
        },
        session: String::new(),
        filed: 0,
        decision: dec(APPROVAL_DENIED, ""),
    };
    assert_eq!(
        grant_outcome(&bare, &now),
        "**Azure access denied**\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| again | strip-owner doesn't file it again |"
    );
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

/// ATC-293: a scoped grant is auth's break-glass request with a scope. It is kept through a
/// restart, goes to the window with its scope, and is shown and heard by its scope first.
#[test]
fn a_scoped_grant_is_shown_by_its_scope() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let a = Approval {
        kind: APPROVAL_BREAK_GLASS.into(),
        scope: "ssh upstairspc".into(),
        id: "bg2".into(),
        approve_url: "https://auth.romaine.life/break-glass/bg2".into(),
        reason: "read its logs".into(),
        minutes: 60,
        ..Approval::default()
    };
    s.add_approval("one", a.clone(), 100).unwrap();
    s.close().unwrap();
    let s = Arc::new(landing_store(&path));
    let post = Server::new(s.clone()).waiting_on("one", &now());
    for want in [
        "**ssh upstairspc requested**",
        "| request | [ssh upstairspc for 60 minutes](https://auth.romaine.life/break-glass/bg2) |",
    ] {
        assert!(
            post.contains(want),
            "the held block lacks {want:?}:\n{post}"
        );
    }
    let window = s.window_approval("one");
    let sent: Approval = gojson::unmarshal(window.as_bytes()).unwrap();
    assert!(
        sent == a && window.contains(r#""kind":"break-glass","scope":"ssh upstairspc""#),
        "the window gets {window}"
    );
    let until = unix() + 3600;
    s.decide(
        &a,
        Decision {
            status: APPROVAL_APPROVED.into(),
            decided_by: "n".into(),
            grant_expires_at: until,
        },
    )
    .unwrap();
    let want = format!(
        "**ssh upstairspc approved**\n\n| | |\n|---|---|\n| until | {} |\n| reason | read its logs |\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| grant | owner-guard lets this session's calls within it past while it lasts |",
        clock_at(until, &now())
    );
    assert_eq!(take(&s, "one"), want);
    let denied = ApprovalRec {
        a,
        session: String::new(),
        filed: 0,
        decision: Decision {
            status: APPROVAL_DENIED.into(),
            decided_by: "n".into(),
            ..Decision::default()
        },
    };
    assert_eq!(
        grant_outcome(&denied, &now()),
        "**ssh upstairspc denied**\n\n| | |\n|---|---|\n| reason | read its logs |\n\n<!-- for-claude -->\n\n| | |\n|---|---|\n| again | strip-owner doesn't file it again |"
    );
}

/// A database from before scopes gains the column as it opens, its requests read with none.
#[test]
fn an_older_database_gains_the_scope() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = landing_store(&path);
    let old = Approval {
        kind: APPROVAL_BREAK_GLASS.into(),
        id: "old".into(),
        approve_url: "https://a/old".into(),
        reason: "r".into(),
        ..Approval::default()
    };
    s.add_approval("one", old, 1).unwrap();
    s.lock()
        .db
        .execute_batch("ALTER TABLE approvals DROP COLUMN scope")
        .unwrap();
    s.close().unwrap();
    let s = landing_store(&path);
    let p = s.pending_approvals();
    assert!(
        p.len() == 1 && p[0].approval.id == "old" && p[0].approval.scope.is_empty(),
        "pending {p:?}"
    );
    let new = Approval {
        kind: APPROVAL_BREAK_GLASS.into(),
        scope: "cluster".into(),
        id: "new".into(),
        approve_url: "https://a/new".into(),
        reason: "r".into(),
        ..Approval::default()
    };
    s.add_approval("two", new, 2).unwrap();
    s.close().unwrap();
    let s = landing_store(&path);
    let got = s.pending_kind("two", APPROVAL_BREAK_GLASS);
    assert!(
        got.as_ref().is_some_and(|a| a.scope == "cluster"),
        "the scoped request reads {got:?}"
    );
}
