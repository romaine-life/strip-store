//! commit_test.go, carried over.

use super::*;

/// A commit handed over is followed by its key across a restart, as a PR is.
#[test]
fn a_commit_handed_over_is_still_delivering_after_a_restart() {
    let (s, path, _t) = open();
    let sha = "7520489aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    let n = Note {
        host: "h".into(),
        repo: "o/at".into(),
        title: "Update menu to v66".into(),
        url: format!("https://h/o/at/commit/{sha}"),
        state: "merged".into(),
        head: sha.into(),
        merge: sha.into(),
        merged: 1000,
        session: "s1".into(),
        pane: "%1".into(),
        ..Note::default()
    };
    s.note(n.clone()).unwrap();
    s.hand(&Note {
        host: "h".into(),
        repo: "o/at".into(),
        merge: sha.into(),
        session: "s1".into(),
        ..Note::default()
    })
    .unwrap();
    s.close().unwrap();
    let again = Store::open(&path).unwrap();
    let d = again.delivering();
    assert!(
        d.len() == 1 && d[0].note.key() == format!("h/o/at@{sha}") && again.owner(&n) == "s1",
        "{d:?}"
    );
}
