//! notice_test.go, carried over.

use super::*;
use crate::store::Row;

/// A PR closed without landing is told as a notice, with no instruction (AGT-31).
#[test]
fn a_pr_closed_without_landing_is_a_notice() {
    let (s, _path, _t) = open();
    let r = Row {
        note: Note {
            title: "Try a thing".into(),
            url: "https://pr/9".into(),
            state: "closed".into(),
            ..Note::default()
        },
        ..Row::default()
    };
    let want = "**Closed without landing**\n\n| | |\n|---|---|\n| PR | [Try a thing](https://pr/9) |\n| state | closed |";
    assert_eq!(s.lock().finished(&r), want);
}
