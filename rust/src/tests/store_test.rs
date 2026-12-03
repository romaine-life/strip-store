//! store_test.go, carried over.

use super::*;
use crate::{Server, ServerLocal};
use std::collections::BTreeMap;
use std::sync::Arc;
use std::time::Duration;
use strip_protocol::{Conversation, ConversationRef, WaitRequest};

#[test]
fn everything_survives_a_restart() {
    let (s, path, _t) = open();
    s.note(pr("one", "awaiting", 10)).unwrap();
    assert!(
        s.save(
            "claude-one",
            0,
            Some(br#"{"focus":{"team":"x"}}"#.as_slice())
        )
        .unwrap()
    );
    s.set_stale(&pr("", "", 0), true).unwrap();
    s.close().unwrap();
    let s = Store::open(&path).unwrap();
    let c = s.conversation("claude-one", "one");
    assert!(
        c.version == 1 && c.state.as_slice() == br#"{"focus":{"team":"x"}}"#,
        "{c:?}"
    );
    let prs = c.prs.clone().unwrap_or_default();
    assert!(
        prs.len() == 1
            && prs[0].state == "awaiting"
            && prs[0].session == "one"
            && prs[0].pane == "%1"
            && c.history.as_ref().map_or(0, Vec::len) == 1,
        "{c:?}"
    );
    let open = s.unfinished();
    assert!(
        open.len() == 1 && open[0].stale && open[0].sessions[0] == "one",
        "{open:?}"
    );
}

#[test]
fn a_second_session_takes_the_pr_from_nobody() {
    let (s, _, _t) = open();
    s.note(pr("one", "awaiting", 10)).unwrap();
    s.note(pr("two", "awaiting", 20)).unwrap();
    assert_eq!(
        s.conversation("claude-one", "one")
            .prs
            .map_or(0, |p| p.len()),
        1
    );
    let c = s.conversation("claude-two", "two");
    assert!(
        c.prs.as_ref().map_or(0, Vec::len) == 1 && c.history.as_ref().map_or(0, Vec::len) == 1,
        "{c:?}"
    );
}

#[test]
fn a_read_with_no_session_links_nobody_and_keeps_a_dismissal_dismissed() {
    let (s, _, _t) = open();
    s.note(pr("one", "awaiting", 10)).unwrap();
    assert!(!s.note(pr("", "awaiting", 20)).unwrap());
    let c = s.conversation("claude-one", "one");
    assert_eq!(c.prs.unwrap()[0].updated, 10);
    assert_eq!(s.unfinished()[0].sessions.len(), 1);
    assert!(
        s.note(pr("", "merged", 30)).unwrap(),
        "a real change reported none"
    );
    let c = s.conversation("claude-one", "one");
    let (prs, h) = (c.prs.unwrap(), c.history.unwrap());
    assert!(prs[0].state == "merged" && prs[0].updated == 10 && h.len() == 2 && h[1].updated == 30);
    assert!(
        s.unfinished().is_empty(),
        "a merged PR is still listed as open"
    );
}

#[test]
fn history_is_bounded() {
    let (s, path, _t) = open();
    let kept = crate::store::HISTORY_KEPT;
    for i in 0..kept + 5 {
        let mut n = pr("one", "awaiting", i as i64);
        n.detail = "x".repeat(i % 7) + &char::from(b'a' + (i % 26) as u8).to_string();
        s.note(n).unwrap();
    }
    assert_eq!(s.conversation("c", "one").history.unwrap().len(), kept);
    s.close().unwrap();
    let again = Store::open(&path).unwrap();
    assert_eq!(again.conversation("c", "one").history.unwrap().len(), kept);
}

#[test]
fn save_refuses_a_stale_version() {
    let (s, _, _t) = open();
    assert!(
        s.save("c", 0, Some(b"1".as_slice())).unwrap(),
        "first save refused"
    );
    assert!(
        !s.save("c", 0, Some(b"2".as_slice())).unwrap(),
        "a save from a stale read went through"
    );
}

#[test]
fn import_takes_links_not_state_and_removes_the_folders() {
    let base = Temp::new();
    let prs = base.join(&["pr-strip"]);
    let note = |repo: &str, n: i64, url: &str, state: &str, updated: i64, session: &str| Note {
        repo: repo.into(),
        number: n,
        url: url.into(),
        state: state.into(),
        updated,
        session: session.into(),
        ..Note::default()
    };
    let done = note("o/done", 1, "https://x/done", "merged", 5, "one");
    write_json(&base.join(&["pr-strip", "o__done__1.json"]), &done);
    write_json(
        &base.join(&["pr-strip", "o__old__2.json"]),
        &note("o/old", 2, "https://x/old", "awaiting", 6, "one"),
    );
    write_json(
        &base.join(&["pr-strip", "o__none__3.json"]),
        &note("o/none", 3, "https://x/none", "awaiting", 7, ""),
    );
    write_json(&base.join(&["pr-strip", "history", "one.jsonl"]), &done);
    let mut cleared = BTreeMap::new();
    cleared.insert("o__done__1.json", 9i64);
    cleared.insert("https://x/other", 3);
    let mut focus = BTreeMap::new();
    focus.insert("team", "kept");
    #[derive(serde::Serialize)]
    struct State<'a> {
        focus: BTreeMap<&'a str, &'a str>,
        cleared: BTreeMap<&'a str, i64>,
    }
    write_json(
        &base.join(&["tmux-strip", "claude-one.json"]),
        &State { focus, cleared },
    );
    std::fs::write(base.join(&["tmux-strip", "claude-one.json.lock"]), b"").unwrap();

    let (s, _, _t) = open();
    s.import(&base.join(&[])).unwrap();
    let c = s.conversation("claude-one", "one");
    assert!(
        c.prs.as_ref().map_or(0, Vec::len) == 2
            && c.history.as_ref().map_or(0, Vec::len) == 1
            && c.version == 1,
        "{c:?}"
    );
    let v: serde_json::Value = serde_json::from_slice(c.state.as_slice()).unwrap();
    assert_eq!(v["focus"]["team"], "kept");
    assert_eq!(v["cleared"]["https://x/done"], 9);
    assert_eq!(v["cleared"]["https://x/other"], 3);
    assert_eq!(v["cleared"].as_object().unwrap().len(), 2);
    let open = s.unfinished();
    assert!(
        open.len() == 1 && open[0].note.repo == "o/old" && open[0].stale,
        "{open:?}"
    );
    for dir in [prs, base.join(&["tmux-strip"])] {
        assert!(!std::path::Path::new(&dir).exists(), "{dir} is still there");
    }
    s.import(&base.join(&[]))
        .expect("a second start with nothing to import");
}

#[test]
fn import_never_overwrites_what_the_store_holds() {
    let base = Temp::new();
    write_json(
        &base.join(&["pr-strip", "o__r__1.json"]),
        &Note {
            host: "forge".into(),
            repo: "o/r".into(),
            number: 1,
            url: "https://x/1".into(),
            state: "awaiting".into(),
            session: "late".into(),
            ..Note::default()
        },
    );
    write_json(
        &base.join(&["tmux-strip", "claude-one.json"]),
        &BTreeMap::from([("old", "yes")]),
    );
    let (s, _, _t) = open();
    s.note(pr("one", "merged", 10)).unwrap();
    s.save("claude-one", 0, Some(br#"{"new":1}"#.as_slice()))
        .unwrap();
    s.import(&base.join(&[])).unwrap();
    let c = s.conversation("claude-one", "one");
    assert!(c.prs.unwrap()[0].state == "merged" && c.state.as_slice() == br#"{"new":1}"#);
}

#[test]
fn wait_wakes_on_news_and_not_on_another_repo() {
    let (s, _, _t) = open();
    let server = Server::new(Arc::new(s));
    let mark = server.mark_for_test("o/r");
    let (tx, rx) = std::sync::mpsc::channel();
    let sv = server.clone();
    std::thread::spawn(move || {
        let _ = tx.send(sv.wait_for_test(&WaitRequest {
            repo: "o/r".into(),
            seq: mark,
            seconds: 30,
        }));
    });
    server.bump("o/other");
    assert!(
        rx.recv_timeout(Duration::from_millis(50)).is_err(),
        "woke for another repo"
    );
    server.bump("o/r");
    let got = rx.recv_timeout(Duration::from_secs(5)).expect("never woke");
    assert_ne!(got, mark);
    let before = server.mark_for_test("o/r");
    server.bump("");
    let w = |seq, seconds| WaitRequest {
        repo: "o/r".into(),
        seq,
        seconds,
    };
    assert_ne!(
        server.wait_for_test(&w(before, 30)),
        before,
        "a reconnect must wake every wait"
    );
    let now = server.mark_for_test("o/r");
    assert_eq!(server.wait_for_test(&w(now, 0)), now);
}

#[test]
fn call_reaches_the_owner_over_its_socket() {
    let _env = ENV.lock().unwrap_or_else(|e| e.into_inner());
    let short = Temp::new();
    // SAFETY: the tests that change the environment hold ENV.
    unsafe { std::env::set_var("XDG_STATE_HOME", &short.0) };
    std::fs::create_dir_all(strip_protocol::dir()).unwrap();
    let (s, _, _t) = open();
    let server = Server::new(Arc::new(s));
    let l = Arc::new(crate::listen().unwrap());
    let (sv, ll) = (server.clone(), l.clone());
    let serving = std::thread::spawn(move || sv.serve(&ll));
    strip_protocol::call_discard("note", &pr("one", "awaiting", 10)).unwrap();
    let mut c = Conversation::default();
    strip_protocol::call(
        "conversation",
        &ConversationRef {
            id: "claude-one".into(),
            session: "one".into(),
        },
        &mut c,
    )
    .unwrap();
    let prs = c.prs.unwrap();
    assert!(prs.len() == 1 && prs[0].title == "T");
    let err = strip_protocol::call_discard("nonsense", &None::<()>).expect_err("nonsense answered");
    assert!(err.0.contains("nonsense"), "{err}");
    l.close();
    serving.join().unwrap().unwrap();
    let _ = ServerLocal(server);
}

// merge-queue's place and the PR it links come from a read of the whole PR: they survive a
// restart, a note without a read keeps them, and any side panel finds the PR by its URL.
#[test]
fn the_place_in_line_is_kept_and_the_pr_found_by_url() {
    let (s, path, _t) = open();
    let mut n = pr("", "awaiting", 10);
    n.head = "abc".into();
    n.queue = "2nd in line, behind #7: X".into();
    n.ahead = "https://x/7".into();
    s.note(n.clone()).unwrap();
    s.close().unwrap();
    let s = Store::open(&path).unwrap();
    s.note(pr("", "awaiting", 20)).unwrap();
    let got = s.pr("https://x/1").expect("found");
    assert!(got.queue == n.queue && got.ahead == n.ahead, "{got:?}");
    assert!(s.pr("https://x/2").is_none());
}

// Go's nil state or reading is NULL, which the columns refuse: the Go's store says so in its
// driver's words, and so does this, and neither keeps it (found by compare_socket.rs).
#[test]
fn a_nil_state_or_reading_is_refused_in_the_gos_words() {
    let (s, _path, _t) = open();
    let err = s.save("c", 0, None).expect_err("a nil state was saved");
    assert_eq!(
        err.0,
        "constraint failed: NOT NULL constraint failed: conversations.state (1299)"
    );
    assert_eq!(
        s.conversation("c", "").version,
        0,
        "a refused save was kept"
    );
    let r = strip_protocol::AccountReading {
        provider: "claude".into(),
        observed: 1,
        ..Default::default()
    };
    let err = s.set_account(r).expect_err("a nil reading was kept");
    assert_eq!(
        err.0,
        "constraint failed: NOT NULL constraint failed: account.reading (1299)"
    );
    assert!(s.account("claude").is_none(), "a refused reading was kept");
}

// A saved state whose dismissals are null keeps them null, as Go's nil map marshals (found
// by compare.rs's compare_import).
#[test]
fn import_keeps_a_null_cleared_null() {
    let (s, _path, t) = open();
    let base = t.join(&["old"]);
    write_json(
        &t.join(&["old", "tmux-strip", "c-one.json"]),
        &serde_json::json!({"cleared": null, "z": 1}),
    );
    s.import(&base).unwrap();
    let states = s.states();
    assert_eq!(
        states.get("c-one").map(Vec::as_slice),
        Some(br#"{"cleared":null,"z":1}"#.as_slice())
    );
}
