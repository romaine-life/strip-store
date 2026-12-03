//! ask_test.go, carried over.

use super::land_test::{landing_store, take};
use super::*;

#[test]
fn asks_are_heard_together_and_only_once_the_window_took_them() {
    let t = Temp::new();
    let s = landing_store(&t.join(&["state.db"]));
    s.ask("one", "first").unwrap();
    s.ask("one", "second").unwrap();
    let tell = s.next("one").unwrap().expect("nothing to tell");
    assert!(tell.text == "first\n\nsecond" && tell.asks(), "{tell:?}");
    // The window didn't take it: it is still there to tell.
    let again = s.next("one").unwrap().unwrap();
    assert_eq!(again.text, tell.text);
    // One sent while the first two went out is kept for the next wake.
    s.ask("one", "third").unwrap();
    assert!(s.told(&tell).unwrap());
    assert_eq!(take(&s, "one"), "third");
    assert_eq!(take(&s, "one"), "", "told twice");
}

#[test]
fn an_ask_survives_the_owner_restarting() {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    let s = Store::open(&path).unwrap();
    s.ask("one", "kept").unwrap();
    s.close().unwrap();
    let s = landing_store(&path);
    assert_eq!(take(&s, "one"), "kept");
}
