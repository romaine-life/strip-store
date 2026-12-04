//! What a peer below Medium integrity, a Claude session's tools on Windows, may ask: the
//! Go's lowpeer.go.

use crate::Error;
use strip_protocol::{GiveRequest, Note, OwnRequest, RemoteWaitRequest, RerunRequest};

/// The requests a Low peer may make.
pub(crate) const LOW_METHODS: [&str; 19] = [
    "note",
    "land",
    "own",
    "give",
    "rerun",
    "remote-wait",
    "continue",
    "approval",
    "conversation",
    "save",
    "ask",
    "changed",
    "pr",
    "ci",
    "mark",
    "wait",
    "hold",
    "check-hold",
    "wake",
];

/// Why a Low peer can't make a request the server has.
pub(crate) fn low_refusal(method: &str) -> Option<&'static str> {
    Some(match method {
        "stop" => "a session can't stop strip-owner, since nothing it runs can start it again",
        "account" => {
            "the account's limits come from at-claude's host, as each turn ends, not from a session"
        }
        "landing" => "no tool a session runs asks it",
        "account-reading" => {
            "the account's reading is read by the side panel, not a session's tools"
        }
        _ => return None,
    })
}

/// Go's `%q`.
pub(crate) fn go_quote(s: &str) -> String {
    let mut out = String::from("\"");
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\u{7}' => out.push_str("\\a"),
            '\u{8}' => out.push_str("\\b"),
            '\u{c}' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            '\u{b}' => out.push_str("\\v"),
            c if (c as u32) < 0x20 || c as u32 == 0x7f => {
                out.push_str(&format!("\\x{:02x}", c as u32))
            }
            c if c.is_control()
                || matches!(c as u32, 0x80..=0x9f | 0xad | 0x200b..=0x200f | 0x2028..=0x202e | 0x2060..=0x2064 | 0xfeff) =>
            {
                if (c as u32) < 0x10000 {
                    out.push_str(&format!("\\u{:04x}", c as u32))
                } else {
                    out.push_str(&format!("\\U{:08x}", c as u32))
                }
            }
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

/// Why the owner refuses a Low peer's request, or nothing when it may make it. A request
/// that doesn't read is left for dispatch to refuse.
pub(crate) fn low_request(method: &str, params: &[u8]) -> Result<(), Error> {
    if !LOW_METHODS.contains(&method) {
        let why = low_refusal(method)
            .unwrap_or("it isn't one of the requests a session's tools make (records/lowpeer.go)");
        return Err(Error(format!(
            "strip-owner doesn't take {} from a process at Low integrity, as a Claude session's tools run: {why}",
            go_quote(method)
        )));
    }
    fn read<T: gojson::Decode + Default + Send>(p: &[u8]) -> Option<T> {
        gojson::unmarshal(p).ok()
    }
    let note: Option<Note> = match method {
        "note" | "land" => read::<Note>(params),
        "own" => read::<OwnRequest>(params).map(|o| o.note),
        "give" => read::<GiveRequest>(params).map(|g| g.note),
        "rerun" => read::<RerunRequest>(params).map(|r| r.note),
        "remote-wait" => read::<RemoteWaitRequest>(params).map(|r| r.note),
        _ => None,
    };
    if let Some(n) = note
        && let Err(e) = low_note(&n)
    {
        return Err(Error(format!(
            "strip-owner doesn't take {}'s {} from a process at Low integrity: {e}",
            n.key(),
            go_quote(method)
        )));
    }
    Ok(())
}

fn all(s: &str, ok: impl Fn(u8) -> bool) -> bool {
    !s.is_empty() && s.bytes().all(ok)
}

/// `^[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+$`
fn repo_name(s: &str) -> bool {
    let name = |b: u8| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'.' | b'-');
    match s.split_once('/') {
        Some((a, b)) => all(a, name) && all(b, name),
        None => false,
    }
}

/// `^[A-Za-z0-9.-]+(:[0-9]+)?$`
fn host_name(s: &str) -> bool {
    let host = |b: u8| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'-');
    match s.split_once(':') {
        Some((h, p)) => all(h, host) && all(p, |b| b.is_ascii_digit()),
        None => all(s, host),
    }
}

/// `^[0-9a-fA-F]{7,64}$`
fn commit_id(s: &str) -> bool {
    (7..=64).contains(&s.len()) && s.bytes().all(|b| b.is_ascii_hexdigit())
}

/// Checks the parts of a Low peer's Note the owner puts into API paths and commands.
pub(crate) fn low_note(n: &Note) -> Result<(), String> {
    let wrapped = format!("/{}/", n.repo);
    if !repo_name(&n.repo) || wrapped.contains("/./") || wrapped.contains("/../") {
        return Err(format!("the repo {} isn't owner/name", go_quote(&n.repo)));
    }
    if !n.host.is_empty() && !host_name(&n.host) {
        return Err(format!("the host {} isn't a host name", go_quote(&n.host)));
    }
    if n.number < 0 {
        return Err(format!("the PR number {} is below 0", n.number));
    }
    if !n.head.is_empty() && !commit_id(&n.head) {
        return Err(format!("the head {} isn't a commit id", go_quote(&n.head)));
    }
    if !n.merge.is_empty() && !commit_id(&n.merge) {
        return Err(format!(
            "the merge commit {} isn't a commit id",
            go_quote(&n.merge)
        ));
    }
    Ok(())
}
