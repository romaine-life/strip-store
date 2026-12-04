//! The server that answers strip-protocol's call: the Go's server.go, hold.go, holdpost.go,
//! wakehook.go and lowpeer.go.

use crate::{Error, Store, sys};
use gojson::{Json, RawMessage};
use socket2::Socket;
use std::collections::{BTreeMap, HashMap};
use std::io::{Read, Write};
use std::net::Shutdown;
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};
use strip_protocol::gostr::path_base;
use strip_protocol::{
    AccountReading, ApprovalRequest, Check, ContinueRequest, ConversationRef, GiveRequest,
    HoldRequest, LEVEL_MEDIUM, Mark, Note, OwnRequest, RemoteWaitRequest, Request, RerunRequest,
    Response, SaveRequest, WaitRequest, table_cell,
};

type Hook<A, R> = Arc<dyn Fn(A) -> R + Send + Sync>;

/// Which checks a held post leaves out.
pub type HideCheck = Arc<dyn Fn(&Check) -> bool + Send + Sync>;

/// What strip-owner hangs on the server: each the Go Server's field of the same name.
pub struct Hooks {
    pub changed: Hook<(), ()>,
    pub listening: Hook<(), bool>,
    pub stop: Hook<(), ()>,
    pub check_hold: Hook<String, ()>,
    pub handed: Hook<Note, ()>,
    pub hook_came: Hook<String, ()>,
    pub rerun: Hook<RerunRequest, Result<String, Error>>,
    pub remote_wait: Hook<RemoteWaitRequest, Result<String, Error>>,
    pub approval: Hook<ApprovalRequest, Result<String, Error>>,
    pub hide_check: Option<HideCheck>,
    pub refused: Hook<(String, Error), ()>,
}

impl Default for Hooks {
    fn default() -> Hooks {
        Hooks {
            changed: Arc::new(|_| {}),
            listening: Arc::new(|_| false),
            stop: Arc::new(|_| {}),
            check_hold: Arc::new(|_| {}),
            handed: Arc::new(|_| {}),
            hook_came: Arc::new(|_| {}),
            rerun: Arc::new(|_| Err(Error("no owner to rerun it".to_string()))),
            remote_wait: Arc::new(|_| Err(Error("no owner to wait on it".to_string()))),
            approval: Arc::new(|_| Err(Error("no owner to file it".to_string()))),
            hide_check: None,
            refused: Arc::new(|_| {}),
        }
    }
}

struct WakeHook {
    sock: Arc<Socket>,
    answered: Mutex<bool>,
    done: Condvar,
}

impl WakeHook {
    fn answer(&self, text: &str) -> Result<(), Error> {
        let mut a = self.answered.lock().unwrap_or_else(|e| e.into_inner());
        if *a {
            return Err(Error("its pr-wake hook has gone".to_string()));
        }
        *a = true;
        let result = gojson::marshal(text).unwrap_or_default();
        let _ = self
            .sock
            .set_write_timeout(Some(strip_protocol::CALL_TIMEOUT));
        let r = respond(&self.sock, &ok_response(&result));
        self.done.notify_all();
        r.map_err(|e| Error(e.to_string()))
    }
    fn gone(&self) {
        let mut a = self.answered.lock().unwrap_or_else(|e| e.into_inner());
        *a = true;
        self.done.notify_all();
    }
}

#[derive(Default)]
struct State {
    seqs: HashMap<String, u64>,
    all: u64,
    holds: BTreeMap<u64, (String, String)>,
    hold_seq: u64,
    wake_hooks: HashMap<String, Arc<WakeHook>>,
    moved: u64,
}

/// Answers call. Changed runs after anything the strip shows changed.
pub struct Server {
    pub store: Arc<Store>,
    pub hooks: Hooks,
    state: Mutex<State>,
    bumped: Condvar,
}

fn ok_response(result: &[u8]) -> Response {
    Response {
        result: RawMessage(Json::parse(result).ok()),
        error: String::new(),
    }
}

fn respond(sock: &Socket, r: &Response) -> std::io::Result<()> {
    let b = gojson::encode_line(r, true).unwrap_or_default();
    (&*sock).write_all(&b)
}

fn decode<T: gojson::Decode + Default + Send>(params: &[u8]) -> Result<T, Error> {
    gojson::unmarshal(params).map_err(|e| Error(e.to_string()))
}

fn js<T: serde::Serialize + ?Sized>(v: &T) -> Result<Vec<u8>, Error> {
    gojson::marshal(v).map_err(|e| Error(e.to_string()))
}

const NULL: &[u8] = b"null";

impl Server {
    pub fn new(store: Arc<Store>) -> Arc<Server> {
        Arc::new(Server {
            store,
            hooks: Hooks::default(),
            state: Mutex::new(State::default()),
            bumped: Condvar::new(),
        })
    }

    /// new with strip-owner's hooks.
    pub fn with_hooks(store: Arc<Store>, hooks: Hooks) -> Arc<Server> {
        Arc::new(Server {
            store,
            hooks,
            state: Mutex::new(State::default()),
            bumped: Condvar::new(),
        })
    }

    fn st(&self) -> std::sync::MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Says repo has news; with repo "", anything may have changed, so every wait looks
    /// again.
    pub fn bump(&self, repo: &str) {
        let mut s = self.st();
        if repo.is_empty() {
            s.all += 1;
        } else {
            *s.seqs.entry(repo.to_string()).or_default() += 1;
        }
        s.moved += 1;
        self.bumped.notify_all();
    }

    fn seq(s: &State, repo: &str) -> u64 {
        s.seqs.get(repo).copied().unwrap_or(0) + s.all
    }

    fn mark(&self, repo: &str) -> u64 {
        Self::seq(&self.st(), repo)
    }

    fn wait(&self, w: &WaitRequest) -> u64 {
        let deadline = Instant::now() + Duration::from_secs(w.seconds.max(0) as u64);
        let mut s = self.st();
        loop {
            let now = Self::seq(&s, &w.repo);
            if now != w.seq {
                return now;
            }
            let left = deadline.saturating_duration_since(Instant::now());
            if left.is_zero() {
                return now;
            }
            let moved = s.moved;
            let (g, _) = self
                .bumped
                .wait_timeout_while(s, left, |s| s.moved == moved)
                .unwrap_or_else(|e| e.into_inner());
            s = g;
        }
    }

    #[cfg(test)]
    pub(crate) fn mark_for_test(&self, repo: &str) -> u64 {
        self.mark(repo)
    }

    #[cfg(test)]
    pub(crate) fn wait_for_test(&self, w: &WaitRequest) -> u64 {
        self.wait(w)
    }

    /// The count of bumps so far, which wait_moved waits past: Go's Moved channel.
    pub fn moved(&self) -> u64 {
        self.st().moved
    }

    /// Waits until a bump past moved, or timeout.
    pub fn wait_moved(&self, moved: u64, timeout: Duration) -> bool {
        let s = self.st();
        let (s, _) = self
            .bumped
            .wait_timeout_while(s, timeout, |s| s.moved == moved)
            .unwrap_or_else(|e| e.into_inner());
        s.moved != moved
    }

    /// Answers one request: the socket's, and call's inside strip-owner.
    pub fn dispatch(&self, method: &str, params: &[u8]) -> Result<Vec<u8>, Error> {
        let st = &self.store;
        let h = &self.hooks;
        match method {
            "note" => {
                let n: Note = decode(params)?;
                let repo = n.repo.clone();
                let r = st.note(n);
                if matches!(r, Ok(true)) {
                    (h.changed)(());
                    self.bump(&repo);
                }
                r.map(|_| NULL.to_vec())
            }
            "land" => {
                let n: Note = decode(params)?;
                st.hand(&n)?;
                (h.handed)(n);
                js(&(h.listening)(()))
            }
            "own" => {
                let o: OwnRequest = decode(params)?;
                st.own(&o.note, &o.session).map(|_| NULL.to_vec())
            }
            "give" => {
                let g: GiveRequest = decode(params)?;
                st.give(&g.note, &g.from, &g.to)?;
                (h.changed)(());
                self.bump(&g.note.repo);
                Ok(NULL.to_vec())
            }
            "rerun" => {
                let r: RerunRequest = decode(params)?;
                js(&(h.rerun)(r)?)
            }
            "remote-wait" => {
                let r: RemoteWaitRequest = decode(params)?;
                js(&(h.remote_wait)(r)?)
            }
            "continue" => {
                let r: ContinueRequest = decode(params)?;
                if r.session.is_empty() {
                    return Err(Error(
                        "continuing is a session's: run it in a Claude or Codex conversation"
                            .to_string(),
                    ));
                }
                js(&st.choose_continue(&r.session, &r.note)?)
            }
            "approval" => {
                let r: ApprovalRequest = decode(params)?;
                r.check().map_err(Error)?;
                js(&(h.approval)(r)?)
            }
            "landing" => {
                let n: Note = decode(params)?;
                js(&st.landing(&n))
            }
            "ask" => {
                let a: strip_protocol::AskRequest = decode(params)?;
                st.ask(&a.session, &a.text)?;
                self.bump("");
                Ok(NULL.to_vec())
            }
            "conversation" => {
                let c: ConversationRef = decode(params)?;
                js(&st.conversation(&c.id, &c.session))
            }
            "pr" => {
                let url: String = decode(params)?;
                match st.pr(&url) {
                    Some(n) => js(&n),
                    None => Ok(NULL.to_vec()),
                }
            }
            "save" => {
                let r: SaveRequest = decode(params)?;
                let saved = st.save(&r.id, r.version, r.state.0.as_deref());
                if matches!(saved, Ok(true)) {
                    (h.changed)(());
                }
                js(&saved?)
            }
            "changed" => {
                (h.changed)(());
                Ok(NULL.to_vec())
            }
            "mark" => {
                let repo: String = decode(params)?;
                js(&Mark {
                    seq: self.mark(&repo),
                    listening: (h.listening)(()),
                })
            }
            "wait" => {
                let w: WaitRequest = decode(params)?;
                js(&self.wait(&w))
            }
            "stop" => {
                (h.stop)(());
                Ok(NULL.to_vec())
            }
            "account" => {
                let r: AccountReading = decode(params)?;
                let kept = st.set_account(r);
                if matches!(kept, Ok(true)) {
                    (h.changed)(());
                }
                kept.map(|_| NULL.to_vec())
            }
            "account-reading" => {
                let provider: String = decode(params)?;
                match st.account(&provider) {
                    Some(r) => js(&r),
                    None => Ok(NULL.to_vec()),
                }
            }
            "ci" => match st.ci_load() {
                Some(l) => js(&l),
                None => Ok(NULL.to_vec()),
            },
            "check-hold" => {
                let session: String = decode(params)?;
                (h.check_hold)(session);
                Ok(NULL.to_vec())
            }
            _ => Err(Error(format!("no method {}", strip_protocol_quote(method)))),
        }
    }

    /// Holds h's session while the caller runs, until release.
    pub fn hold(self: &Arc<Self>, h: HoldRequest) -> Box<dyn FnOnce() + Send> {
        let id = {
            let mut s = self.st();
            s.hold_seq += 1;
            let id = s.hold_seq;
            s.holds.insert(id, (h.session, h.label));
            id
        };
        (self.hooks.changed)(());
        let me = self.clone();
        Box::new(move || {
            me.st().holds.remove(&id);
            (me.hooks.changed)(());
        })
    }

    /// The label of the newest hold on session, "" for none.
    pub fn held(&self, session: &str) -> String {
        let s = self.st();
        s.holds
            .iter()
            .rev()
            .find(|(_, h)| h.0 == session)
            .map(|(_, h)| h.1.clone())
            .unwrap_or_default()
    }

    /// What holds session's window, as it names it, "" for nothing.
    pub fn waiting(&self, session: &str) -> String {
        let label = self.held(session);
        if !label.is_empty() {
            return label;
        }
        self.store.waiting(session)
    }

    fn held_labels(&self, session: &str) -> Vec<String> {
        let s = self.st();
        s.holds
            .values()
            .filter(|h| h.0 == session)
            .map(|h| h.1.clone())
            .collect()
    }

    /// What at-claude's held block shows for session (ATC-183).
    pub fn waiting_on(&self, session: &str, now: &gotime::Time) -> String {
        let mut prs: std::collections::BTreeSet<String> =
            self.store.waiting_phases(session).into_keys().collect();
        let remote = self.store.remote_waits(session);
        let mut sentences: Vec<String> = Vec::new();
        for label in self.held_labels(session) {
            if let Some((key, _)) = held_pr(&self.store, session, &label) {
                prs.insert(key);
                continue;
            }
            let sentence = hold_sentence(&label);
            if !sentences.contains(&sentence) {
                sentences.push(sentence);
            }
        }
        let (posts, approvals) = self.store.approval_posts(session, now);
        let hide = self.hooks.hide_check.clone();
        let hide_ref: Option<&dyn Fn(&Check) -> bool> =
            hide.as_deref().map(|f| f as &dyn Fn(&Check) -> bool);
        if posts.len() == 1 && prs.is_empty() && sentences.is_empty() {
            return posts[0].clone();
        }
        if prs.len() == 1 && sentences.is_empty() && posts.is_empty() {
            let key = prs.iter().next().unwrap();
            return self
                .store
                .hold_post(key, remote.contains(key), hide_ref, now);
        }
        if prs.is_empty() && sentences.len() == 1 && posts.is_empty() {
            return sentences[0].clone();
        }
        if prs.is_empty() && sentences.is_empty() && posts.is_empty() {
            return String::new();
        }
        let mut b = format!(
            "**Waiting on {} things**\n\n| | |\n|---|---|\n",
            prs.len() + sentences.len() + posts.len()
        );
        for row in &approvals {
            b.push_str(row);
            b.push('\n');
        }
        for key in &prs {
            if let Some((pr, waiting)) = self.store.hold_line(key, remote.contains(key)) {
                b.push_str(&format!("| {pr} | {waiting} |\n"));
            }
        }
        sentences.sort();
        for s in &sentences {
            b.push_str(&format!("| {} | |\n", table_cell(s)));
        }
        b.trim_end_matches('\n').to_string()
    }

    /// Answers session's waiting pr-wake hook with text.
    pub fn wake_hook(&self, session: &str, text: &str) -> Result<(), Error> {
        let h = self.st().wake_hooks.get(session).cloned();
        match h {
            None => Err(Error(
                "no pr-wake hook waits for it: its turn hasn't ended".to_string(),
            )),
            Some(h) => h.answer(text),
        }
    }

    /// Answers one request per connection until the listener closes.
    pub fn serve(self: &Arc<Self>, l: &sys::Listener) -> Result<(), Error> {
        loop {
            let conn = match l.accept() {
                Ok(Some(c)) => c,
                Ok(None) => return Ok(()),
                Err(e) => return Err(e),
            };
            let me = self.clone();
            let accepted = gotime::Time::now();
            std::thread::spawn(move || me.answer(Arc::new(conn), accepted));
        }
    }

    /// Answers conn's one request.
    fn answer(self: &Arc<Self>, conn: Arc<Socket>, accepted: gotime::Time) {
        let level = sys::peer_level(&conn, &accepted);
        let Some(req) = read_request(&conn) else {
            let _ = conn.shutdown(Shutdown::Both);
            return;
        };
        let params = req
            .params
            .0
            .as_ref()
            .map(|j| j.to_bytes())
            .unwrap_or_default();
        if level < LEVEL_MEDIUM
            && let Err(e) = crate::lowpeer::low_request(&req.method, &params)
        {
            (self.hooks.refused)((req.method.clone(), e.clone()));
            let _ = respond(
                &conn,
                &Response {
                    error: e.0,
                    ..Response::default()
                },
            );
            let _ = conn.shutdown(Shutdown::Both);
            return;
        }
        match req.method.as_str() {
            "hold" => self.answer_hold(&conn, &params),
            "wake" => self.answer_wake(&conn, &params),
            _ => {
                let resp = match self.dispatch(&req.method, &params) {
                    Ok(result) => ok_response(&result),
                    Err(e) => Response {
                        error: e.0,
                        ..Response::default()
                    },
                };
                let _ = respond(&conn, &resp);
            }
        }
        let _ = conn.shutdown(Shutdown::Both);
    }

    fn answer_hold(self: &Arc<Self>, conn: &Arc<Socket>, params: &[u8]) {
        let h: Result<HoldRequest, _> = decode(params);
        let h = match h {
            Ok(h) if !h.session.is_empty() && !h.label.is_empty() => h,
            _ => {
                let _ = respond(
                    conn,
                    &Response {
                        error: "a hold needs a session and a label".to_string(),
                        ..Response::default()
                    },
                );
                return;
            }
        };
        let release = self.hold(h);
        if respond(conn, &ok_response(b"true")).is_ok() {
            let mut b = [0u8; 4096];
            while matches!((&**conn).read(&mut b), Ok(n) if n > 0) {}
        }
        release();
    }

    fn answer_wake(self: &Arc<Self>, conn: &Arc<Socket>, params: &[u8]) {
        let session: String = match decode(params) {
            Ok(s) if !String::is_empty(&s) => s,
            _ => {
                let _ = respond(
                    conn,
                    &Response {
                        error: "a wake needs a session".to_string(),
                        ..Response::default()
                    },
                );
                return;
            }
        };
        let h = Arc::new(WakeHook {
            sock: conn.clone(),
            answered: Mutex::new(false),
            done: Condvar::new(),
        });
        let older = self.st().wake_hooks.insert(session.clone(), h.clone());
        if let Some(o) = older {
            let _ = o.answer("");
        }
        let watcher = h.clone();
        let reader = conn.clone();
        std::thread::spawn(move || {
            let mut b = [0u8; 4096];
            while matches!((&*reader).read(&mut b), Ok(n) if n > 0) {}
            watcher.gone();
        });
        (self.hooks.hook_came)(session.clone());
        {
            let a = h.answered.lock().unwrap_or_else(|e| e.into_inner());
            let _a = h
                .done
                .wait_while(a, |a| !*a)
                .unwrap_or_else(|e| e.into_inner());
        }
        let mut s = self.st();
        if s.wake_hooks
            .get(&session)
            .is_some_and(|x| Arc::ptr_eq(x, &h))
        {
            s.wake_hooks.remove(&session);
        }
    }
}

/// Reads one request from conn, as Go's json.Decoder reads the first value.
fn read_request(conn: &Socket) -> Option<Request> {
    let mut buf = Vec::new();
    let mut b = vec![0u8; 64 << 10];
    loop {
        match gojson::decode_first::<Request>(&buf, None) {
            Ok(r) => return Some(r),
            Err(e) if e.kind() == gojson::Kind::Eof || e.to_string() == "unexpected EOF" => {}
            Err(_) => return None,
        }
        match (&*conn).read(&mut b) {
            Ok(0) | Err(_) => return None,
            Ok(n) => buf.extend_from_slice(&b[..n]),
        }
    }
}

/// Go's %q of a method name.
fn strip_protocol_quote(s: &str) -> String {
    crate::lowpeer::go_quote(s)
}

impl strip_protocol::Local for ServerLocal {
    fn dispatch(&self, method: &str, params: &[u8]) -> Result<Vec<u8>, String> {
        self.0.dispatch(method, params).map_err(|e| e.0)
    }
    fn hold(&self, h: HoldRequest) -> Box<dyn FnOnce() + Send> {
        self.0.hold(h)
    }
}

/// The server as strip-protocol's Local, so strip-owner answers its own calls.
pub struct ServerLocal(pub Arc<Server>);

/// `^(?:landing|delivering) (\S+) #(\d+)$`
fn land_hold(label: &str) -> Option<(String, String)> {
    let rest = label
        .strip_prefix("landing ")
        .or_else(|| label.strip_prefix("delivering "))?;
    let i = rest.find(' ')?;
    let (repo, num) = (&rest[..i], &rest[i + 1..]);
    let num = num.strip_prefix('#')?;
    if repo.is_empty()
        || !non_space(repo)
        || num.is_empty()
        || !num.bytes().all(|b| b.is_ascii_digit())
    {
        return None;
    }
    Some((repo.to_string(), num.to_string()))
}

/// Go regexp's \S: anything but its \s, [\t\n\f\r ].
fn non_space(s: &str) -> bool {
    !s.contains(['\t', '\n', '\x0c', '\r', ' '])
}

/// `^(\S+(?: [a-z][-a-z]*)?) (\S+/\S+)#(\d+)$`
fn tool_hold(label: &str) -> Option<(String, String, String)> {
    let parts: Vec<&str> = label.split(' ').collect();
    let (cmd, target) = match parts.as_slice() {
        [a, b, c] if is_sub(b) => (format!("{a} {b}"), *c),
        [a, b] => (a.to_string(), *b),
        _ => return None,
    };
    if cmd.split(' ').any(|p| p.is_empty() || !non_space(p)) || !non_space(target) {
        return None;
    }
    let i = target.rfind('#')?;
    let (repo, num) = (&target[..i], &target[i + 1..]);
    if num.is_empty() || !num.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    let b = repo.as_bytes();
    if !(1..b.len().saturating_sub(1)).any(|i| b[i] == b'/') {
        return None;
    }
    Some((cmd, repo.to_string(), num.to_string()))
}

fn is_sub(s: &str) -> bool {
    let b = s.as_bytes();
    !b.is_empty()
        && b[0].is_ascii_lowercase()
        && b.iter().all(|c| c.is_ascii_lowercase() || *c == b'-')
}

/// Go's strconv.Atoi as hold labels read it: a number out of range is its limit.
fn atoi(s: &str) -> i64 {
    s.parse::<i64>()
        .unwrap_or(if s.is_empty() { 0 } else { i64::MAX })
}

/// What a tool's hold on no PR is waiting for, as a sentence.
pub fn hold_sentence(label: &str) -> String {
    if let Some((repo, num)) = land_hold(label) {
        if label.starts_with("delivering") {
            return format!("Waiting for {repo} #{num} to be delivered");
        }
        return format!("Waiting for {repo} #{num} to land");
    }
    if let Some(ids) = label.strip_prefix("wp wait ") {
        let f: Vec<&str> = ids.split_whitespace().collect();
        if f.len() == 1 {
            return format!("Waiting for {} to close", f[0]);
        }
        if let Some((last, rest)) = f.split_last() {
            return format!("Waiting for {} and {last} to close", rest.join(", "));
        }
    }
    if label == "pull-request logs" {
        return "Following a CI job's log".to_string();
    }
    if let Some((cmd, repo, num)) = tool_hold(label) {
        let pr = format!("{} #{num}", path_base(&repo));
        match cmd.as_str() {
            "pull-request apply-watch" => return format!("Waiting for {pr}'s apply"),
            "pull-request manual-apply" => return format!("Waiting for {pr}'s manual apply"),
            "pull-request merge-watch" => return format!("Waiting for {pr} to merge"),
            "pull-request watch" => return format!("Waiting for {pr}'s checks"),
            "pull-request ready" => return format!("Waiting for {pr} to be ready"),
            _ => {}
        }
    }
    format!("Waiting on {label}")
}

/// The PR a hold's label names, and its phase.
fn held_pr(store: &Store, session: &str, label: &str) -> Option<(String, String)> {
    if let Some((repo, num)) = land_hold(label) {
        return store.phase_of(session, &repo, atoi(&num));
    }
    if let Some((_, repo, num)) = tool_hold(label) {
        return store.phase_of(session, &path_base(&repo), atoi(&num));
    }
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn hold_labels_read_as_the_gos_patterns() {
        assert_eq!(
            hold_sentence("landing pr #12"),
            "Waiting for pr #12 to land"
        );
        assert_eq!(
            hold_sentence("delivering pr #12"),
            "Waiting for pr #12 to be delivered"
        );
        assert_eq!(
            hold_sentence("wp wait ATT-1 ATT-2 ATT-3"),
            "Waiting for ATT-1, ATT-2 and ATT-3 to close"
        );
        assert_eq!(
            hold_sentence("pull-request watch romaine-life/pr#7"),
            "Waiting for pr #7's checks"
        );
        assert_eq!(
            hold_sentence("pull-request romaine-life/pr#7"),
            "Waiting on pull-request romaine-life/pr#7"
        );
        assert_eq!(hold_sentence("x a/b#1#2"), "Waiting on x a/b#1#2");
        assert_eq!(
            tool_hold("x a/b#1#2").map(|t| t.1),
            Some("a/b#1".to_string())
        );
        assert!(tool_hold("x /b#1").is_none());
    }
}
