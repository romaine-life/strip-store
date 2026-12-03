//! tocome_test.go, carried over.

use super::*;
use crate::store::Row;
use strip_protocol::{
    CHECK_PASSED, CHECK_WAITING, Delivery, STAGE_CLUSTER, STAGE_INSTALL, StepDone, Target, Timing,
};

fn delivered(repo: &str, tool: &str, stage: &str, at: i64, took: i64) -> Delivery {
    Delivery {
        done: true,
        targets: vec![Target {
            repo: repo.into(),
            tool: tool.into(),
            steps: vec![StepDone {
                stage: stage.into(),
                at,
                took,
            }],
            ..Target::default()
        }],
        ..Delivery::default()
    }
}

/// ATC-223: a PR's steps to come are the ones the last PR delivered on its repo went
/// through that it hasn't reached, in their order, named as they show once done.
#[test]
fn steps_to_come_follow_the_last_delivery() {
    let last = Row {
        note: Note {
            host: "forgejo".into(),
            repo: "o/r".into(),
            number: 1,
            state: "merged".into(),
            opened: 100,
            ci_started: 110,
            ci_finished: 200,
            merged: 300,
            release: CHECK_PASSED.into(),
            release_started: 310,
            released: 400,
            ..Note::default()
        },
        land: true,
        delivery: delivered("o/r", "r", STAGE_INSTALL, 500, 60),
        ..Row::default()
    };
    let older = Row {
        note: Note {
            host: "forgejo".into(),
            repo: "o/r".into(),
            number: 0,
            state: "merged".into(),
            opened: 10,
            merged: 20,
            ..Note::default()
        },
        land: true,
        delivery: delivered("o/r", "r", STAGE_CLUSTER, 30, 0),
        ..Row::default()
    };
    let elsewhere = Row {
        note: Note {
            host: "forgejo".into(),
            repo: "o/other".into(),
            number: 9,
            state: "merged".into(),
            opened: 100,
            merged: 900,
            ..Note::default()
        },
        land: true,
        delivery: delivered("o/other", "x", STAGE_INSTALL, 950, 0),
        ..Row::default()
    };
    let now = Row {
        note: Note {
            host: "forgejo".into(),
            repo: "o/r".into(),
            number: 2,
            state: "CI running".into(),
            opened: 1000,
            ci_started: 1010,
            ..Note::default()
        },
        land: true,
        ..Row::default()
    };
    let (s, _path, _t) = open();
    {
        let mut st = s.lock();
        st.prs.clear();
        st.prs.insert("1".into(), last);
        st.prs.insert("0".into(), older);
        st.prs.insert("9".into(), elsewhere);
        st.prs.insert("2".into(), now);
        st.timings.clear();
        st.timings.insert(
            format!("o/r\x00{STAGE_INSTALL}"),
            vec![Timing {
                seconds: 60,
                ..Timing::default()
            }],
        );
    }
    let steps = |r: &Row| -> Vec<String> {
        s.lock()
            .view(r)
            .to_come
            .iter()
            .map(|c| c.step.clone())
            .collect()
    };
    let row = |key: &str| s.lock().prs[key].clone();
    assert_eq!(
        steps(&row("2")),
        ["merged", "release", "install r"],
        "under CI, to come"
    );
    let at = jiff::Timestamp::from_second(1100)
        .unwrap()
        .to_zoned(jiff::tz::TimeZone::system());
    let post = s.hold_post("2", false, None, &at);
    assert!(
        post.contains("| CI | ")
            && post.contains("| merged |  |  | ")
            && post.contains("| install r |  |  | 1m |"),
        "the held post doesn't list the steps to come after its own:\n{post}"
    );
    let mut now = row("2");
    now.note.state = "merged".into();
    now.note.merged = 1100;
    now.note.release = CHECK_WAITING.into();
    now.note.release_started = 1110;
    now.delivery = Delivery {
        targets: vec![Target {
            repo: "o/r".into(),
            tool: "r".into(),
            ..Target::default()
        }],
        ..Delivery::default()
    };
    s.lock().prs.insert("2".into(), now.clone());
    assert_eq!(steps(&now), ["install r"], "releasing, to come");
    now.delivery.done = true;
    s.lock().prs.insert("2".into(), now.clone());
    let got = steps(&now);
    assert!(got.is_empty(), "delivered, still to come: {got:?}");
    let new = Row {
        note: Note {
            host: "forgejo".into(),
            repo: "o/new".into(),
            number: 1,
            state: "CI running".into(),
            ..Note::default()
        },
        ..Row::default()
    };
    let got = steps(&new);
    assert!(
        got.is_empty(),
        "on a repo nothing was delivered on, to come: {got:?}"
    );
}
