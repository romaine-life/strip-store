//! account_test.go, carried over.

use super::*;
use crate::Server;
use gojson::{Json, RawMessage};
use std::sync::Arc;
use strip_protocol::AccountReading;

fn reading(observed: i64, j: &str) -> AccountReading {
    AccountReading {
        provider: "claude".into(),
        observed,
        reading: RawMessage(Some(Json::parse(j.as_bytes()).unwrap())),
    }
}

fn text(r: &AccountReading) -> String {
    String::from_utf8(r.reading.0.as_ref().unwrap().to_bytes()).unwrap()
}

/// The newest reading of the account's limits is kept, an older one arriving late is not,
/// and the reading outlives strip-owner (ATC-96).
#[test]
fn the_account_keeps_the_newest_reading() {
    let (s, path, _t) = open();
    assert!(s.account("claude").is_none(), "a new store has a reading");
    for (observed, j, kept) in [
        (10, r#"{"a":1}"#, true),
        (5, r#"{"a":0}"#, false),
        (10, r#"{"a":2}"#, false),
        (11, r#"{"a":3}"#, true),
    ] {
        assert_eq!(
            s.set_account(reading(observed, j)).unwrap(),
            kept,
            "{observed}"
        );
    }
    s.close().unwrap();
    let s = Store::open(&path).unwrap();
    let r = s.account("claude").expect("after reopening");
    assert!(r.observed == 11 && text(&r) == r#"{"a":3}"#, "{r:?}");
}

/// The side panel reads the newest reading whole, and nothing before one is held (ATC-252).
#[test]
fn the_account_reading_is_read_whole() {
    let (s, _path, _t) = open();
    let s = Arc::new(s);
    let server = Server::new(s.clone());
    let got = server.dispatch("account-reading", br#""claude""#).unwrap();
    assert_eq!(got, b"null", "before a reading");
    s.set_account(reading(7, r#"{"five_hour":null}"#)).unwrap();
    let got = server.dispatch("account-reading", br#""claude""#).unwrap();
    let r: AccountReading = gojson::unmarshal(&got).unwrap();
    assert!(
        r.observed == 7 && text(&r) == r#"{"five_hour":null}"#,
        "after a reading: {}",
        String::from_utf8_lossy(&got)
    );
}
