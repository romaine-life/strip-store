//! lowpeer_test.go, carried over.

use super::*;
use crate::lowpeer::{LOW_METHODS, low_refusal, low_request};
use strip_protocol::{
    AccountReading, AskRequest, ConversationRef, GiveRequest, HoldRequest, OwnRequest,
    RemoteWaitRequest, RerunRequest, SaveRequest, WORK_PACKAGES, WaitRequest,
};

fn params<T: serde::Serialize + ?Sized>(v: &T) -> Vec<u8> {
    gojson::marshal(v).unwrap()
}

/// A Low peer may make the requests a session's tools make, with Notes whose repo, host and
/// commits can't become a path or an option; it may not stop the owner, report the
/// account's limits, or make a request no session tool makes.
#[test]
fn low_requests() {
    let good = Note {
        host: "forgejo.romaine.life".into(),
        repo: "romaine-life/agent-tools".into(),
        number: 7,
        head: "0123456789abcdef0123456789abcdef01234567".into(),
        ..Note::default()
    };
    let commit = Note {
        host: "forgejo.romaine.life".into(),
        repo: "romaine-life/fzt-frontend".into(),
        merge: "abcdef0".into(),
        ..Note::default()
    };
    let null = params(&None::<()>);
    let allowed: Vec<(&str, Vec<u8>)> = vec![
        ("note", params(&good)),
        ("land", params(&commit)),
        (
            "own",
            params(&OwnRequest {
                note: good.clone(),
                session: "s".into(),
            }),
        ),
        (
            "give",
            params(&GiveRequest {
                note: good.clone(),
                from: "s".into(),
                to: "t".into(),
            }),
        ),
        (
            "rerun",
            params(&RerunRequest {
                note: good.clone(),
                reason: "runner died".into(),
                ..RerunRequest::default()
            }),
        ),
        (
            "remote-wait",
            params(&RemoteWaitRequest {
                note: good.clone(),
                session: "s".into(),
            }),
        ),
        (
            "conversation",
            params(&ConversationRef {
                id: "claude-s".into(),
                session: "s".into(),
            }),
        ),
        (
            "save",
            params(&SaveRequest {
                id: "claude-s".into(),
                ..SaveRequest::default()
            }),
        ),
        (
            "ask",
            params(&AskRequest {
                session: "s".into(),
                text: "hi".into(),
            }),
        ),
        ("changed", null.clone()),
        ("pr", params("https://forgejo.romaine.life/o/r/pulls/1")),
        ("ci", null.clone()),
        ("mark", params(WORK_PACKAGES)),
        (
            "wait",
            params(&WaitRequest {
                repo: "o/r".into(),
                ..WaitRequest::default()
            }),
        ),
        (
            "hold",
            params(&HoldRequest {
                session: "s".into(),
                label: "pull-request watch".into(),
            }),
        ),
        ("check-hold", params("s")),
        ("wake", params("s")),
    ];
    for (method, input) in &allowed {
        if let Err(e) = low_request(method, input) {
            panic!("{method}: {e}");
        }
    }
    let refused: Vec<(&str, Vec<u8>, &str)> = vec![
        ("stop", null.clone(), "can't stop strip-owner"),
        (
            "account",
            params(&AccountReading {
                provider: "claude".into(),
                ..AccountReading::default()
            }),
            "at-claude's host",
        ),
        ("landing", params(&good), "no tool a session runs"),
        ("account-reading", params("claude"), "side panel"),
        ("new-one", null.clone(), "isn't one of the requests"),
    ];
    for (method, input, says) in &refused {
        match low_request(method, input) {
            Err(e) if e.0.contains(says) => {}
            other => panic!("{method}: {other:?}, want it refused saying {says:?}"),
        }
    }
    let with = |n: &Note, change: &dyn Fn(&mut Note)| {
        let mut n = n.clone();
        change(&mut n);
        n
    };
    let bad = [
        (
            "repo outside owner/name",
            with(&good, &|n| n.repo = "o/r/../../admin".into()),
        ),
        ("repo of dots", with(&good, &|n| n.repo = "../r".into())),
        (
            "host with a path",
            with(&good, &|n| n.host = "evil.example/x?".into()),
        ),
        (
            "head an option",
            with(&good, &|n| n.head = "--upload-pack=calc".into()),
        ),
        ("merge an option", with(&commit, &|n| n.merge = "-o".into())),
        ("number below 0", with(&good, &|n| n.number = -1)),
    ];
    for (name, n) in &bad {
        let reqs: Vec<(&str, Vec<u8>)> = vec![
            ("note", params(n)),
            ("land", params(n)),
            (
                "own",
                params(&OwnRequest {
                    note: n.clone(),
                    session: "s".into(),
                }),
            ),
            (
                "give",
                params(&GiveRequest {
                    note: n.clone(),
                    from: "s".into(),
                    ..GiveRequest::default()
                }),
            ),
            (
                "rerun",
                params(&RerunRequest {
                    note: n.clone(),
                    ..RerunRequest::default()
                }),
            ),
            (
                "remote-wait",
                params(&RemoteWaitRequest {
                    note: n.clone(),
                    session: "s".into(),
                }),
            ),
        ];
        for (method, input) in &reqs {
            assert!(
                low_request(method, input).is_err(),
                "{name}: {method} was taken"
            );
        }
    }
    // The Go's map of refusals, here a match: none of them is also allowed.
    for method in ["stop", "account", "landing", "account-reading"] {
        assert!(low_refusal(method).is_some(), "{method} has no refusal");
        assert!(
            !LOW_METHODS.contains(&method),
            "{method} is both allowed and refused"
        );
    }
}
