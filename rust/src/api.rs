//! The store's methods, as the Go's exported ones.

use crate::store::*;
use crate::{Error, Store};
use rusqlite::{OptionalExtension, params};
use std::collections::{BTreeMap, BTreeSet};
use strip_protocol::gostr::path_base;
use strip_protocol::{
    AccountReading, CILoad, Check, Conversation, Delivery, Note, Notice, RunEvent, Timing,
    clock_at, code, head_title, link, new_notice,
};

/// One unfinished PR and the sessions holding it.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct OpenPR {
    pub note: Note,
    pub stale: bool,
    pub land: bool,
    pub sessions: Vec<String>,
}

/// A merged PR still on its way to delivered.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct DeliveringPR {
    pub note: Note,
    pub delivery: Delivery,
}

/// A PR landing with something for its session to fix, found on head.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Problem {
    pub note: Note,
    pub head: String,
}

/// Something a session hasn't heard (land.go's Tell).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Tell {
    pub session: String,
    pub text: String,
    pub(crate) key: String,
    pub(crate) problem: String,
    pub(crate) done: bool,
    pub(crate) landed: Option<Vec<String>>,
    pub(crate) asks: i64,
    pub(crate) remote: bool,
    pub(crate) approval: bool,
}

impl Tell {
    /// Whether it holds lines sent back from the card.
    pub fn asks(&self) -> bool {
        self.asks != 0
    }
    /// The PR it tells of, the approval, or LANDED_KEY; "" for lines from the card.
    pub fn key(&self) -> &str {
        &self.key
    }
}

/// The key of the one wake that tells a session that continues its PRs have all landed.
pub const LANDED_KEY: &str = "landed";

gojson::go_struct! {
    /// A topic's last applied ntfy message.
    pub struct Cursor as "stripstore.Cursor" {
        pub id: String = "id" as "string",
        pub time: i64 = "time" as "int64",
    }
}

/// A delivered PR's release record still to go on its work package.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct TicketRecord {
    pub key: String,
    pub ticket: String,
    pub text: String,
    pub close: bool,
    pub commented: bool,
}

impl TicketRecord {
    /// The work package's project-based ID, as its URL ends.
    pub fn id(&self) -> String {
        path_base(&self.ticket)
    }
}

/// A workflow run as its events said it.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Run {
    pub repo: String,
    pub number: i64,
    pub id: i64,
    pub workflow: String,
    pub event: String,
    pub status: String,
    /// the status its first event said
    pub first: String,
    pub sha: String,
    /// when its first event was sent
    pub seen: i64,
    /// when an event first said it was running
    pub started: i64,
    /// when an event first said it was over
    pub stopped: i64,
}

impl Run {
    pub fn over(&self) -> bool {
        run_over(&self.status)
    }
    /// Its first event came while it waited, so it was seen from its start.
    pub fn whole(&self) -> bool {
        self.first == "waiting" || self.first == "blocked"
    }
}

/// Whether a run's status says it is over.
pub fn run_over(status: &str) -> bool {
    matches!(status, "success" | "failure" | "cancelled" | "skipped")
}

/// How long runs are kept: 30 days.
const RUNS_KEPT: i64 = 30 * 24 * 3600;

// A grant's outcomes.
pub const APPROVAL_APPROVED: &str = "approved";
pub const APPROVAL_DENIED: &str = "denied";
pub const APPROVAL_EXPIRED: &str = "expired";
pub const APPROVAL_REVOKED: &str = "revoked";
pub const APPROVAL_GONE: &str = "gone";

gojson::go_struct! {
    /// A grant filed with auth.
    pub struct Approval as "stripstore.Approval" {
        pub kind: String = "kind" as "string",
        #[serde(skip_serializing_if = "String::is_empty")]
        pub scope: String = "scope" as "string",
        pub id: String = "id" as "string",
        pub approve_url: String = "approveUrl" as "string",
        pub request_expires_at: i64 = "requestExpiresAt" as "int64",
        pub reason: String = "reason" as "string",
        pub minutes: i64 = "minutes" as "int",
    }
}

impl Approval {
    pub fn key(&self) -> String {
        format!("approval {} {}", self.kind, self.id)
    }
    /// The grant in words: a scoped grant's scope first and alone ("ssh upstairspc",
    /// ATC-293), "Break-glass" for one with none, or "Azure access".
    fn what(&self) -> &str {
        match self.kind.as_str() {
            strip_protocol::APPROVAL_BREAK_GLASS if !self.scope.is_empty() => &self.scope,
            strip_protocol::APPROVAL_AZURE => "Azure access",
            _ => "Break-glass",
        }
    }
}

gojson::go_struct! {
    /// A grant's decision.
    pub struct Decision as "stripstore.Decision" {
        pub status: String = "status" as "string",
        pub decided_by: String = "decidedBy" as "string",
        pub grant_expires_at: i64 = "grantExpiresAt" as "int64",
    }
}

impl Decision {
    pub fn decided(&self) -> bool {
        !self.status.is_empty() && self.status != "pending"
    }
}

/// A grant waiting for Nelson, and the session that asked.
#[derive(Clone, Debug, Default, PartialEq)]
pub struct PendingApproval {
    pub session: String,
    pub approval: Approval,
}

fn sqlr<T>(r: rusqlite::Result<T>) -> Result<T, Error> {
    r.map_err(sql)
}

impl Store {
    /// Records a tool's decision and says whether anything the strip shows changed.
    pub fn note(&self, mut n: Note) -> Result<bool, Error> {
        if n.url.is_empty() {
            return Err(Error("a PR record needs its URL".to_string()));
        }
        let mut s = self.lock();
        let key = n.key();
        let r = s.prs.get(&key).cloned().unwrap_or_default();
        if n.head.is_empty() {
            n.head = r.note.head.clone();
            n.checks = r.note.checks.clone();
            n.opened = r.note.opened;
            n.merged = r.note.merged;
            n.queue = r.note.queue.clone();
            n.ahead = r.note.ahead.clone();
            apply_stages(&r.note, &mut n);
        }
        let news = r.note.url.is_empty() || r.note.state != n.state || r.note.detail != n.detail;
        let changed = news
            || r.note.title != n.title
            || !checks_equal(&r.note.checks, &n.checks)
            || stages_of(&r.note) != stages_of(&n)
            || r.note.queue != n.queue
            || r.note.ahead != n.ahead;
        let linked_pane = r.links.get(&n.session).cloned();
        let linked = linked_pane.is_some();
        let new_link =
            !n.session.is_empty() && (!linked || linked_pane.as_deref() != Some(&n.pane));
        // As the Go's next row: the note and what landing kept, but neither stale nor the
        // head a problem was found on, which the Go's row literal leaves out.
        let mut next = Row {
            note: n.clone(),
            stale: false,
            problem_head: String::new(),
            ..r.clone()
        };
        let finished = r.land && !r.done() && n.done();
        if finished {
            next.problem.clear();
            next.told.clear();
        }
        if n.session.is_empty() && !r.note.url.is_empty() {
            next.note.updated = r.note.updated;
        }
        let mut tell: Vec<String> = Vec::new();
        if news {
            tell.extend(r.links.keys().cloned());
        }
        if !n.session.is_empty() && !linked {
            tell.push(n.session.clone());
        }
        next.note.session.clear();
        next.note.pane.clear();
        let event = Note {
            updated: n.updated,
            ..next.note.clone()
        };
        let times = strip_protocol::finished(&event);
        {
            let tx = sqlr(s.db.unchecked_transaction())?;
            write_row(&tx, &next)?;
            if new_link {
                write_link(&tx, &key, &n.session, &n.pane)?;
            }
            for session in &tell {
                write_history(&tx, session, &event)?;
                trim_history(&tx, session)?;
            }
            write_timings(&tx, &times)?;
            sqlr(tx.commit())?;
        }
        for t in times {
            s.add_timing(t);
        }
        if new_link {
            next.links.insert(n.session.clone(), n.pane.clone());
        }
        s.prs.insert(key.clone(), next);
        for session in &tell {
            s.remember(session, event.clone());
        }
        if finished {
            let r = s.prs[&key].clone();
            s.write_landing(&r)?;
            s.write_delivery(&r)?;
        }
        Ok(changed || new_link)
    }

    /// id's saved state, with the PRs and history of its session.
    pub fn conversation(&self, id: &str, session: &str) -> Conversation {
        let s = self.lock();
        let c = s.conversations.get(id);
        let mut out = Conversation {
            version: c.map_or(0, |c| c.version),
            state: strip_protocol::Bytes(c.map(|c| c.state.clone())),
            history: s.history.get(session).filter(|h| !h.is_empty()).cloned(),
            prs: None,
        };
        let mut prs = Vec::new();
        for r in s.prs.values() {
            if let Some(pane) = r.links.get(session) {
                let mut n = s.view(r);
                n.session = session.to_string();
                n.pane = pane.clone();
                prs.push(n);
            }
        }
        prs.sort_by_key(|a| std::cmp::Reverse(a.updated));
        if !prs.is_empty() {
            out.prs = Some(prs);
        }
        out
    }

    /// The PR at url as a strip shows it, whichever conversation holds it, if any.
    pub fn pr(&self, url: &str) -> Option<Note> {
        let s = self.lock();
        s.prs
            .values()
            .find(|r| r.note.url == url)
            .map(|r| s.view(r))
    }

    /// Replaces id's state if nobody saved since version was read, and says whether it did.
    /// None is Go's nil, which the database refuses, as it refuses the Go's.
    pub fn save(&self, id: &str, version: i64, state: Option<&[u8]>) -> Result<bool, Error> {
        let mut s = self.lock();
        if s.conversations.get(id).map_or(0, |c| c.version) != version {
            return Ok(false);
        }
        let next = Conv {
            version: version + 1,
            state: state.unwrap_or_default().to_vec(),
        };
        sqlr(s.db.execute(
            "INSERT INTO conversations (id, version, state) VALUES (?, ?, ?)
		ON CONFLICT (id) DO UPDATE SET version = excluded.version, state = excluded.state",
            params![id, next.version, state],
        ))?;
        s.conversations.insert(id.to_string(), next);
        Ok(true)
    }

    /// Every conversation's saved state, by its id.
    pub fn states(&self) -> BTreeMap<String, Vec<u8>> {
        let s = self.lock();
        s.conversations
            .iter()
            .map(|(k, c)| (k.clone(), c.state.clone()))
            .collect()
    }

    /// Passes every conversation's state to change and saves each one it changes, and says
    /// whether it changed any.
    pub fn rewrite(
        &self,
        mut change: impl FnMut(&str, &[u8]) -> Option<Vec<u8>>,
    ) -> Result<bool, Error> {
        let mut s = self.lock();
        let mut any = false;
        let mut ids: Vec<String> = s.conversations.keys().cloned().collect();
        ids.sort();
        for id in ids {
            let c = s.conversations[&id].clone();
            let Some(state) = change(&id, &c.state) else {
                continue;
            };
            let next = Conv {
                version: c.version + 1,
                state,
            };
            sqlr(s.db.execute(
                "UPDATE conversations SET version = ?, state = ? WHERE id = ?",
                params![next.version, next.state, id],
            ))?;
            s.conversations.insert(id, next);
            any = true;
        }
        Ok(any)
    }

    /// Every PR still open as far as the records know.
    pub fn unfinished(&self) -> Vec<OpenPR> {
        let s = self.lock();
        s.prs
            .values()
            .filter(|r| !(r.done() && !r.note.releasing()))
            .map(|r| OpenPR {
                note: r.note.clone(),
                stale: r.stale,
                land: r.land,
                sessions: r.links.keys().cloned().collect(),
            })
            .collect()
    }

    /// Marks whether a PR's saved state may be out of date.
    pub fn set_stale(&self, n: &Note, stale: bool) -> Result<(), Error> {
        let mut s = self.lock();
        let key = n.key();
        match s.prs.get(&key) {
            None => return Ok(()),
            Some(r) if r.stale == stale => return Ok(()),
            _ => {}
        }
        sqlr(s.db.execute(
            "UPDATE prs SET stale = ? WHERE key = ?",
            params![stale, key],
        ))?;
        if let Some(r) = s.prs.get_mut(&key) {
            r.stale = stale;
        }
        Ok(())
    }

    /// Saves times, ones already held counting once.
    pub fn add_timings(&self, times: &[Timing]) -> Result<(), Error> {
        let mut s = self.lock();
        {
            let tx = sqlr(s.db.unchecked_transaction())?;
            write_timings(&tx, times)?;
            sqlr(tx.commit())?;
        }
        for t in times {
            s.add_timing(t.clone());
        }
        Ok(())
    }

    /// Whether the store holds enough whole PRs' times on repo to go on.
    pub fn timed(&self, repo: &str) -> bool {
        let s = self.lock();
        s.timings
            .get(&format!("{repo}\x00{}", strip_protocol::WHOLE_PR))
            .is_some_and(|l| l.len() >= TIMED_ENOUGH)
    }

    /// The median of name's recent times on repo, 0 with none.
    pub fn usual(&self, repo: &str, name: &str) -> i64 {
        self.lock().usual(repo, name)
    }

    /// Keeps r unless a reading as new is held, and says whether it kept it.
    pub fn set_account(&self, r: AccountReading) -> Result<bool, Error> {
        let mut s = self.lock();
        if let Some(held) = s.accounts.get(&r.provider)
            && held.observed >= r.observed
        {
            return Ok(false);
        }
        // Go's nil reading is NULL, which the column refuses.
        let reading: Option<Vec<u8>> = r.reading.0.as_ref().map(|j| j.to_bytes());
        sqlr(s.db.execute(
            "INSERT INTO account (provider, observed, reading) VALUES (?, ?, ?)
		ON CONFLICT (provider) DO UPDATE SET observed = excluded.observed, reading = excluded.reading",
            params![r.provider, r.observed, reading],
        ))?;
        s.accounts.insert(r.provider.clone(), r);
        Ok(true)
    }

    /// The newest reading of provider's limits.
    pub fn account(&self, provider: &str) -> Option<AccountReading> {
        self.lock().accounts.get(provider).cloned()
    }

    /// Keeps text for session.
    pub fn ask(&self, session: &str, text: &str) -> Result<(), Error> {
        let s = self.lock();
        sqlr(s.db.execute(
            "INSERT INTO ask (session, text) VALUES (?, ?)",
            params![session, text],
        ))?;
        Ok(())
    }

    /// Keeps l as the newest CI load reading.
    pub fn set_ci_load(&self, l: CILoad) -> Result<(), Error> {
        let data = marshal(&l)?;
        let mut s = self.lock();
        sqlr(s.db.execute(
            "INSERT INTO ci_load (id, reading) VALUES (1, ?)
		ON CONFLICT (id) DO UPDATE SET reading = excluded.reading",
            params![data.as_bytes()],
        ))?;
        s.ci_load = Some(l);
        Ok(())
    }

    /// The newest CI load reading, if there is one.
    pub fn ci_load(&self) -> Option<CILoad> {
        self.lock().ci_load.clone()
    }

    /// Keeps c as topic's last applied message.
    pub fn set_cursor(&self, topic: &str, c: &Cursor) -> Result<(), Error> {
        let s = self.lock();
        sqlr(s.db.execute(
            "INSERT INTO stream_cursor (topic, id, time) VALUES (?, ?, ?)
		ON CONFLICT (topic) DO UPDATE SET id = excluded.id, time = excluded.time",
            params![topic, c.id, c.time],
        ))?;
        Ok(())
    }

    /// topic's last applied message, if one is kept.
    pub fn cursor(&self, topic: &str) -> Option<Cursor> {
        let s = self.lock();
        s.db.query_row(
            "SELECT id, time FROM stream_cursor WHERE topic = ?",
            params![topic],
            |q| {
                Ok(Cursor {
                    id: q.get(0)?,
                    time: q.get(1)?,
                })
            },
        )
        .ok()
    }

    /// Forgets topic's cursor.
    pub fn drop_cursor(&self, topic: &str) -> Result<(), Error> {
        let s = self.lock();
        sqlr(s.db.execute("DELETE FROM stream_cursor WHERE topic = ?", params![topic]))?;
        Ok(())
    }

    /// The release records still to go on their work packages, oldest key first.
    pub fn ticket_records(&self) -> Result<Vec<TicketRecord>, Error> {
        let s = self.lock();
        let mut st = sqlr(s.db.prepare(
            "SELECT key, ticket, text, close, commented FROM ticket_records ORDER BY key",
        ))?;
        let v = sqlr(st.query_map([], |q| {
            Ok(TicketRecord {
                key: q.get(0)?,
                ticket: q.get(1)?,
                text: q.get(2)?,
                close: q.get(3)?,
                commented: q.get(4)?,
            })
        }))?
        .collect::<Result<Vec<_>, _>>();
        sqlr(v)
    }

    /// Records that key's release record is on its work package.
    pub fn ticket_commented(&self, key: &str) -> Result<(), Error> {
        let s = self.lock();
        sqlr(s.db.execute(
            "UPDATE ticket_records SET commented = 1 WHERE key = ?",
            params![key],
        ))?;
        Ok(())
    }

    /// Ends key's record.
    pub fn ticket_recorded(&self, key: &str) -> Result<(), Error> {
        let s = self.lock();
        sqlr(s.db.execute("DELETE FROM ticket_records WHERE key = ?", params![key]))?;
        Ok(())
    }

    /// Every PR handed over that hasn't finished.
    pub fn in_flight(&self) -> Vec<Note> {
        let s = self.lock();
        s.prs
            .values()
            .filter(|r| r.in_flight())
            .map(|r| r.note.clone())
            .collect()
    }

    /// session claims the PR if nobody owns it.
    pub fn own(&self, n: &Note, session: &str) -> Result<(), Error> {
        let mut s = self.lock();
        let key = n.key();
        if !s.prs.contains_key(&key) {
            return Err(Error(format!("{key} isn't recorded")));
        }
        s.claim(&key, session).map(|_| ())
    }

    /// The session that owns the PR, "" for none.
    pub fn owner(&self, n: &Note) -> String {
        let s = self.lock();
        s.prs
            .get(&n.key())
            .map(|r| r.owner.clone())
            .unwrap_or_default()
    }

    /// The owner, from, gives the PR's landing to to, "" to free it.
    pub fn give(&self, n: &Note, from: &str, to: &str) -> Result<(), Error> {
        let mut s = self.lock();
        let key = n.key();
        let Some(r) = s.prs.get(&key) else {
            return Err(Error(format!("{key} isn't recorded here")));
        };
        if r.owner.is_empty() {
            return Err(Error(format!(
                "nobody owns {key}: the next session to hand it over will"
            )));
        }
        if r.owner != from {
            return Err(Error(format!(
                "session {} owns {key}, and only it can give it up",
                r.owner
            )));
        }
        let linked = r.links.contains_key(to);
        {
            let tx = sqlr(s.db.unchecked_transaction())?;
            write_owner(&tx, &key, to)?;
            if !to.is_empty() && !linked {
                write_link(&tx, &key, to, "")?;
            }
            sqlr(tx.commit())?;
        }
        let r = s.prs.get_mut(&key).unwrap();
        r.owner = to.to_string();
        if !to.is_empty() && !linked {
            r.links.insert(to.to_string(), String::new());
        }
        // A continue on it was the giver's choice, not the new owner's (SES-465).
        s.set_continue(&key, false)
    }

    /// Has session go on once the PR n names lands (ATC-295): it chooses it, so nothing is
    /// filed or approved. The PR must be one the session handed over and still in flight,
    /// so a continue never outlives what it was for (SES-465). It is woken once every PR it
    /// named has landed, with their release records together, and their work package is
    /// left open; that wake ends it. Says what it will hear.
    pub fn choose_continue(&self, session: &str, n: &Note) -> Result<String, Error> {
        let mut s = self.lock();
        let key = n.key();
        match s.prs.get(&key) {
            Some(r) if r.land && r.owner != session => {
                return Err(Error(
                    "that PR isn't this session's: continue names a PR this session handed over"
                        .to_string(),
                ));
            }
            Some(r) if r.land && !r.in_flight() => {
                return Err(Error(
                    "that PR has finished: its release record is on its work package".to_string(),
                ));
            }
            Some(r) if r.land => {}
            _ => {
                return Err(Error("strip-owner isn't landing that PR: continue names a PR this session handed over, once it is open".to_string()));
            }
        }
        s.set_continue(&key, true)?;
        Ok(CONTINUE_LINE.to_string())
    }

    /// Whether the PR n names has its session go on once it lands.
    pub fn continues(&self, n: &Note) -> bool {
        self.lock().continues.contains(&n.key())
    }

    /// The session whose window is alerted now the PR is delivered, "" for none.
    pub fn alert_for(&self, n: &Note) -> String {
        let s = self.lock();
        let Some(r) = s.prs.get(&n.key()) else {
            return String::new();
        };
        if r.owner.is_empty()
            || !r.land
            || r.note.state != "merged"
            || !r.delivery.done
            || !r.delivery.quiet
            || s.owns_in_flight(&r.owner)
        {
            return String::new();
        }
        r.owner.clone()
    }

    /// The session whose window shows the PR's release record, and that record.
    pub fn show_for(&self, n: &Note) -> (String, String) {
        let s = self.lock();
        let Some(r) = s.prs.get(&n.key()) else {
            return (String::new(), String::new());
        };
        if r.owner.is_empty()
            || !r.land
            || r.note.state != "merged"
            || !r.delivery.done
            || !r.delivery.quiet
        {
            return (String::new(), String::new());
        }
        (r.owner.clone(), s.finished(r))
    }

    /// Marks a recorded PR for landing; n.session owns it if nobody does.
    pub fn hand(&self, n: &Note) -> Result<(), Error> {
        let mut s = self.lock();
        let key = n.key();
        if !s.prs.contains_key(&key) {
            return Ok(());
        }
        s.claim(&key, &n.session)?;
        s.mark(&key)
    }

    /// Whether a GitHub PR is next to land in its repo.
    pub fn front(&self, n: &Note) -> bool {
        let s = self.lock();
        let Some(me) = s.prs.get(&n.key()) else {
            return false;
        };
        if !me.land || me.done() || !me.problem.is_empty() {
            return false;
        }
        !s.prs.values().any(|r| {
            !std::ptr::eq(r, me)
                && r.land
                && !r.done()
                && r.problem.is_empty()
                && r.note.host == me.note.host
                && r.note.repo == me.note.repo
                && r.before(me)
        })
    }

    /// Whether a PR is marked for landing and not finished.
    pub fn landing(&self, n: &Note) -> bool {
        let s = self.lock();
        s.prs.get(&n.key()).is_some_and(|r| r.land && !r.done())
    }

    /// Records what stops a PR landing, with the head it was found on, and says whether
    /// that is news.
    pub fn trouble(&self, n: &Note, problem: &str, head: &str) -> Result<bool, Error> {
        let mut s = self.lock();
        let head = if problem.is_empty() { "" } else { head };
        let key = n.key();
        let Some(r) = s.prs.get_mut(&key) else {
            return Ok(false);
        };
        if !r.land || r.problem == problem && r.problem_head == head {
            return Ok(false);
        }
        let news = r.problem != problem;
        r.problem = problem.to_string();
        r.problem_head = head.to_string();
        if news {
            r.told.clear();
        }
        let r = r.clone();
        s.write_landing(&r)?;
        Ok(news)
    }

    /// What stops a PR landing or delivering that its session is to hear.
    pub fn problem(&self, n: &Note) -> String {
        let s = self.lock();
        match s.prs.get(&n.key()) {
            Some(r) if r.land => r.problem.clone(),
            _ => String::new(),
        }
    }

    /// The PR with key has nothing for its owner to hear under its own key.
    pub fn quiet(&self, key: &str) -> bool {
        let s = self.lock();
        match s.prs.get(key) {
            None => true,
            Some(r) => !r.land || r.problem.is_empty() && r.note.state != "closed",
        }
    }

    /// session's PRs landing with a problem found on a head.
    pub fn problems(&self, session: &str) -> Vec<Problem> {
        let s = self.lock();
        s.prs
            .values()
            .filter(|r| {
                r.owner == session
                    && r.land
                    && !r.done()
                    && !r.problem.is_empty()
                    && !r.problem_head.is_empty()
            })
            .map(|r| Problem {
                note: r.note.clone(),
                head: r.problem_head.clone(),
            })
            .collect()
    }

    /// Clears a PR's problem once its head is no longer the one it was found on.
    pub fn moot(&self, n: &Note, head: &str) -> Result<bool, Error> {
        let mut s = self.lock();
        let key = n.key();
        let Some(r) = s.prs.get_mut(&key) else {
            return Ok(false);
        };
        if !r.land
            || r.done()
            || r.problem.is_empty()
            || r.problem_head.is_empty()
            || r.problem_head == head
        {
            return Ok(false);
        }
        r.problem.clear();
        r.problem_head.clear();
        r.told.clear();
        let r = r.clone();
        s.write_landing(&r)?;
        Ok(true)
    }

    /// The first thing session hasn't heard.
    pub fn next(&self, session: &str) -> Result<Option<Tell>, Error> {
        let s = self.lock();
        let (text, last) = s.asks(session)?;
        if last != 0 {
            return Ok(Some(Tell {
                session: session.to_string(),
                text,
                asks: last,
                ..Tell::default()
            }));
        }
        let mut landed: Vec<&Row> = Vec::new();
        let mut flying = false;
        for r in s.prs.values() {
            if r.owner != session || !r.land {
                continue;
            }
            let named = s.continues.contains(&r.key());
            flying = flying || named && r.in_flight();
            let mut t = Tell {
                session: session.to_string(),
                key: r.key(),
                problem: r.problem.clone(),
                done: r.done(),
                ..Tell::default()
            };
            let told = r.told.contains(session);
            if !r.problem.is_empty() && !told {
                t.text = r.problem.clone();
                return Ok(Some(t));
            } else if r.done() && r.note.state != "merged" && !told {
                t.text = s.finished(r);
                return Ok(Some(t));
            } else if r.done() && !r.delivering() && !told && named {
                landed.push(r);
            }
        }
        if !landed.is_empty() && !flying {
            landed.sort_by(|a, b| {
                if a.before(b) {
                    std::cmp::Ordering::Less
                } else {
                    std::cmp::Ordering::Greater
                }
            });
            let posts: Vec<String> = landed.iter().map(|r| s.finished(r)).collect();
            return Ok(Some(Tell {
                session: session.to_string(),
                key: LANDED_KEY.to_string(),
                text: posts.join("\n\n"),
                landed: Some(landed.iter().map(|r| r.key()).collect()),
                ..Tell::default()
            }));
        }
        if let Some(t) = remote_next(&s, session) {
            return Ok(Some(t));
        }
        Ok(approval_next(&s, session, &now_local()))
    }

    /// Marks t heard by its session, once its window has taken it, and says whether it
    /// marked anything.
    pub fn told(&self, t: &Tell) -> Result<bool, Error> {
        let mut s = self.lock();
        if t.asks != 0 {
            sqlr(s.db.execute(
                "DELETE FROM ask WHERE session = ? AND id <= ?",
                params![t.session, t.asks],
            ))?;
            return Ok(true);
        }
        if t.remote {
            return remote_told(&mut s, t);
        }
        if t.approval {
            return approval_told(&mut s, t);
        }
        if let Some(landed) = &t.landed {
            let mut marked = false;
            for key in landed {
                let Some(r) = s.prs.get_mut(key) else {
                    continue;
                };
                if r.owner != t.session
                    || !r.land
                    || !r.problem.is_empty()
                    || r.note.state != "merged"
                    || r.delivering()
                    || r.told.contains(&t.session)
                {
                    continue;
                }
                r.hear(&t.session);
                let r = r.clone();
                s.write_landing(&r)?;
                s.set_continue(key, false)?;
                marked = true;
            }
            return Ok(marked);
        }
        let Some(r) = s.prs.get_mut(&t.key) else {
            return Ok(false);
        };
        if r.owner != t.session
            || !r.land
            || r.problem != t.problem
            || r.done() != t.done
            || r.told.contains(&t.session)
        {
            return Ok(false);
        }
        if t.done && t.problem.is_empty() {
            r.problem_head.clear();
        }
        r.hear(&t.session);
        let r = r.clone();
        if t.done && r.note.state != "merged" && s.continues.contains(&r.key()) {
            // Closed without landing: a continue on it has nothing left to wait for.
            s.set_continue(&r.key(), false)?;
        }
        s.write_landing(&r)?;
        Ok(true)
    }

    /// Whether the PR is on its way to delivered.
    pub fn is_delivering(&self, n: &Note) -> bool {
        self.lock()
            .prs
            .get(&n.key())
            .is_some_and(|r| r.delivering())
    }

    /// Every merged PR still on its way to delivered.
    pub fn delivering(&self) -> Vec<DeliveringPR> {
        let s = self.lock();
        s.prs
            .values()
            .filter(|r| r.delivering())
            .map(|r| DeliveringPR {
                note: r.note.clone(),
                delivery: r.delivery.clone(),
            })
            .collect()
    }

    /// Records how far the PR's delivery has come and what stops it, and says whether that
    /// is news.
    pub fn deliver(&self, n: &Note, mut d: Delivery, problem: &str) -> Result<bool, Error> {
        let mut s = self.lock();
        let key = n.key();
        let continues = {
            let Some(r) = s.prs.get(&key) else {
                return Ok(false);
            };
            if !r.land {
                return Ok(false);
            }
            !r.owner.is_empty() && s.continues.contains(&key)
        };
        let r = s.prs.get_mut(&key).unwrap();
        let news = marshal(&r.delivery)? != marshal(&d)? || r.problem != problem;
        if !news {
            return Ok(false);
        }
        if r.problem != problem {
            r.problem = problem.to_string();
            r.problem_head.clear();
            r.told.clear();
        }
        let landed = d.done && !r.delivery.done;
        if d.done && r.delivery.done {
            d.quiet = r.delivery.quiet;
            d.continues = r.delivery.continues;
        }
        if landed {
            r.told.clear();
            // The release record says a session that chose to go on did (ATC-295).
            d.quiet = !continues;
            d.continues = continues;
            if d.quiet && !r.owner.is_empty() {
                let owner = r.owner.clone();
                r.hear(&owner);
            }
        }
        r.delivery = d;
        let r = r.clone();
        s.write_landing(&r)?;
        s.write_delivery(&r)?;
        if landed && r.note.state == "merged" && !r.delivery.ticket.is_empty() {
            s.add_ticket_record(&r, !r.delivery.quiet)?;
        }
        Ok(true)
    }

    /// What session waits for, as its window's hold names it, "" for nothing.
    pub fn waiting(&self, session: &str) -> String {
        let s = self.lock();
        let hold = approval_hold(&s, session);
        if !hold.is_empty() {
            return hold;
        }
        let (mut first, mut remote): (Option<&Row>, Option<&Row>) = (None, None);
        for r in s.prs.values() {
            if r.waits(session) && first.is_none_or(|f| r.before(f)) {
                first = Some(r);
            }
            if r.remote_waits(session) && remote.is_none_or(|f| r.before(f)) {
                remote = Some(r);
            }
        }
        match (first, remote) {
            (None, Some(r)) => remote_hold(r),
            (None, None) => String::new(),
            (Some(f), _) if !f.done() => {
                format!("landing {} #{}", path_base(&f.note.repo), f.note.number)
            }
            (Some(f), _) => {
                let usual = |repo: &str, stage: &str| s.usual(repo, stage);
                f.delivery.doing(&usual)
            }
        }
    }

    /// The phase of each PR session waits on, by key.
    pub fn waiting_phases(&self, session: &str) -> BTreeMap<String, String> {
        let s = self.lock();
        s.prs
            .iter()
            .filter(|(_, r)| r.waits(session) || r.remote_waits(session))
            .map(|(k, r)| (k.clone(), r.note.phase().to_string()))
            .collect()
    }

    /// The PRs session waits on from outside, by key.
    pub fn remote_waits(&self, session: &str) -> BTreeSet<String> {
        let s = self.lock();
        s.prs
            .iter()
            .filter(|(_, r)| r.remote_waits(session))
            .map(|(k, _)| k.clone())
            .collect()
    }

    /// The PR named repo #number that session most likely means, and its phase.
    pub fn phase_of(&self, session: &str, repo: &str, number: i64) -> Option<(String, String)> {
        let s = self.lock();
        phase_of(&s, session, repo, number)
    }

    /// session waits on the PR from outside (AGT-59).
    pub fn wait(&self, n: &Note, session: &str) -> Result<(), Error> {
        let mut s = self.lock();
        let key = n.key();
        let r = s.prs.get(&key);
        if session.is_empty() {
            return Err(Error(
                "a remote wait is a session's: run it in a Claude or Codex conversation"
                    .to_string(),
            ));
        }
        let Some(r) = r else {
            return Err(Error(format!("{key} isn't recorded here")));
        };
        if r.owner == session {
            return Err(Error(format!(
                "this session owns {key}, so it hears its landing already"
            )));
        }
        let waiting = r.waiters.contains_key(session);
        let linked = r.links.contains_key(session);
        if waiting && linked {
            return Ok(());
        }
        {
            let tx = sqlr(s.db.unchecked_transaction())?;
            if !waiting {
                sqlr(tx.execute(
                    "INSERT INTO land_waiters (key, session, heard) VALUES (?, ?, '')",
                    params![key, session],
                ))?;
            }
            if !linked {
                write_link(&tx, &key, session, "")?;
            }
            sqlr(tx.commit())?;
        }
        let r = s.prs.get_mut(&key).unwrap();
        if !waiting {
            r.waiters.insert(session.to_string(), String::new());
        }
        if !linked {
            r.links.insert(session.to_string(), String::new());
        }
        Ok(())
    }

    /// Marks a PR someone waits on for following, and says whether it is delivering.
    pub fn follow_waited(&self, n: &Note) -> Result<bool, Error> {
        let mut s = self.lock();
        let key = n.key();
        let Some(r) = s.prs.get(&key) else {
            return Ok(false);
        };
        if r.waiters.is_empty() {
            return Ok(false);
        }
        if !r.land && r.note.state == "merged" {
            s.mark(&key)?;
        }
        Ok(s.prs[&key].delivering())
    }

    /// Whether session's remote wait on the PR is over.
    pub fn remote_over(&self, n: &Note, session: &str) -> bool {
        let s = self.lock();
        s.prs
            .get(&n.key())
            .is_some_and(|r| r.waiters.contains_key(session) && r.remote_over())
    }

    /// Records a grant session asked for.
    pub fn add_approval(&self, session: &str, a: Approval, filed: i64) -> Result<(), Error> {
        let mut s = self.lock();
        if s.approvals.contains_key(&a.key()) {
            return Err(Error(format!("{} {} is recorded already", a.kind, a.id)));
        }
        sqlr(s.db.execute(
            "INSERT INTO approvals (kind, id, session, approve_url, request_expires_at, reason, minutes, filed, scope) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
            params![a.kind, a.id, session, a.approve_url, a.request_expires_at, a.reason, a.minutes, filed, a.scope],
        ))?;
        s.approvals.insert(
            a.key(),
            ApprovalRec {
                a,
                session: session.to_string(),
                filed,
                decision: Decision::default(),
            },
        );
        Ok(())
    }

    /// session's pending grant of kind, if any.
    pub fn pending_kind(&self, session: &str, kind: &str) -> Option<Approval> {
        let s = self.lock();
        pending_for(&s, session)
            .into_iter()
            .find(|a| a.a.kind == kind)
            .map(|a| a.a.clone())
    }

    /// Every pending grant, by key.
    pub fn pending_approvals(&self) -> Vec<PendingApproval> {
        let s = self.lock();
        s.approvals
            .values()
            .filter(|a| a.pending())
            .map(|a| PendingApproval {
                session: a.session.clone(),
                approval: a.a.clone(),
            })
            .collect()
    }

    /// Records a's decision, and says whether it was news.
    pub fn decide(&self, a: &Approval, d: Decision) -> Result<bool, Error> {
        let mut s = self.lock();
        let key = a.key();
        match s.approvals.get(&key) {
            Some(r) if r.pending() && d.decided() => {}
            _ => return Ok(false),
        }
        sqlr(s.db.execute(
            "UPDATE approvals SET outcome = ?, decided_by = ?, grant_expires_at = ? WHERE kind = ? AND id = ?",
            params![d.status, d.decided_by, d.grant_expires_at, a.kind, a.id],
        ))?;
        let r = s.approvals.get_mut(&key).unwrap();
        r.decision = d;
        Ok(true)
    }

    /// session's first pending grant as JSON, for its window, "" for none.
    pub fn window_approval(&self, session: &str) -> String {
        let s = self.lock();
        pending_for(&s, session)
            .first()
            .and_then(|a| marshal(&a.a).ok())
            .unwrap_or_default()
    }

    /// Records a run's event, sent at at, and returns the run as kept.
    pub fn put_run(&self, repo: &str, sha: &str, e: &RunEvent, at: i64) -> Result<Run, Error> {
        let s = self.lock();
        let (mut r, found) = run(&s, repo, e.number)?;
        if !found {
            r = Run {
                repo: repo.to_string(),
                number: e.number,
                seen: at,
                first: e.status.clone(),
                ..Run::default()
            };
        }
        r.id = e.id;
        r.workflow = e.workflow.clone();
        r.event = e.event.clone();
        r.status = e.status.clone();
        if !sha.is_empty() {
            r.sha = sha.to_string();
        }
        if e.status == "running" && r.started == 0 {
            r.started = at;
        } else if run_over(&e.status) && r.stopped == 0 {
            r.stopped = at;
            if r.started == 0 && e.status != "skipped" {
                r.started = at;
            }
        } else if !run_over(&e.status) {
            r.stopped = 0;
        }
        let mut res = s.db.execute(
            "INSERT INTO runs (repo, number, id, workflow, event, status, first, sha, seen, started, stopped)
		VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
		ON CONFLICT (repo, number) DO UPDATE SET id = excluded.id, workflow = excluded.workflow,
			event = excluded.event, status = excluded.status, sha = excluded.sha,
			started = excluded.started, stopped = excluded.stopped",
            params![r.repo, r.number, r.id, r.workflow, r.event, r.status, r.first, r.sha, r.seen, r.started, r.stopped],
        );
        if res.is_ok() && !found {
            res =
                s.db.execute("DELETE FROM runs WHERE seen < ?", params![at - RUNS_KEPT]);
        }
        match res {
            Ok(_) => Ok(r),
            Err(e) => Err(sql(e)),
        }
    }

    /// The run repo's number, if it is kept whole since runs were kept.
    pub fn known_run(&self, repo: &str, number: i64) -> Option<Run> {
        let s = self.lock();
        match run(&s, repo, number) {
            Ok((r, true)) if r.whole() && r.seen >= runs_from(&s) => Some(r),
            _ => None,
        }
    }

    /// Every run on repo's commit sha, newest first, and whether the list is complete
    /// since since.
    pub fn runs_on(&self, repo: &str, sha: &str, since: i64) -> (Vec<Run>, bool) {
        runs_where(self, "repo = ? AND sha = ?", since, &[&repo, &sha])
    }

    /// Every whole run of repo's workflow seen since since, newest first.
    pub fn runs_of(&self, repo: &str, workflow: &str, since: i64) -> (Vec<Run>, bool) {
        let (all, complete) = runs_where(
            self,
            "repo = ? AND workflow = ? AND seen >= ?",
            since,
            &[&repo, &workflow, &since],
        );
        (all.into_iter().filter(Run::whole).collect(), complete)
    }

    /// Records from when runs are kept.
    pub fn set_runs_from(&self, at: i64) -> Result<(), Error> {
        let s = self.lock();
        sqlr(s.db.execute(
            "INSERT INTO stream_meta (key, value) VALUES ('runs_from', ?)
		ON CONFLICT (key) DO UPDATE SET value = excluded.value",
            params![at],
        ))?;
        Ok(())
    }

    /// The held block's post for the PR with key.
    pub fn hold_post(
        &self,
        key: &str,
        remote: bool,
        hide: Option<&dyn Fn(&Check) -> bool>,
        now: &gotime::Time,
    ) -> String {
        let s = self.lock();
        let Some(r) = s.prs.get(key) else {
            return String::new();
        };
        let n = s.view(r);
        let head = if remote {
            strip_protocol::remote_holding(&n)
        } else {
            strip_protocol::hold_heading(&n)
        };
        let usual = |repo: &str, stage: &str| s.usual(repo, stage);
        strip_protocol::headed_hold_post(
            &head,
            &n,
            &r.delivery,
            s.ci_load.as_ref(),
            &usual,
            hide,
            now,
        )
    }

    /// The PR's row in a held block's table, and what is under way for it.
    pub(crate) fn hold_line(&self, key: &str, remote: bool) -> Option<(String, String)> {
        let s = self.lock();
        let r = s.prs.get(key)?;
        let n = s.view(r);
        let head = if remote {
            strip_protocol::remote_holding(&n)
        } else {
            strip_protocol::hold_heading(&n)
        };
        let mut chars = head.chars();
        let first = chars
            .next()
            .map(|c| c.to_lowercase().to_string())
            .unwrap_or_default();
        Some((strip_protocol::pr_link(&n), first + chars.as_str()))
    }

    /// The posts and table rows of session's pending grants that hold it.
    pub(crate) fn approval_posts(
        &self,
        session: &str,
        now: &gotime::Time,
    ) -> (Vec<String>, Vec<String>) {
        let s = self.lock();
        let mut posts = Vec::new();
        let mut rows = Vec::new();
        for a in pending_for(&s, session) {
            posts.push(approval_post(&a.a, now));
            rows.push(format!(
                "| {} | waiting for Nelson's decision |",
                approval_link(&a.a)
            ));
        }
        (posts, rows)
    }
}

/// stagesOf(r.Note).put(&n): n takes r's stage times.
fn apply_stages(r: &Note, n: &mut Note) {
    n.ci_started = r.ci_started;
    n.ci_finished = r.ci_finished;
    n.merge = r.merge.clone();
    n.release = r.release.clone();
    n.release_started = r.release_started;
    n.released = r.released;
    n.release_run = r.release_run.clone();
}

pub(crate) fn phase_of(
    s: &Inner,
    session: &str,
    repo: &str,
    number: i64,
) -> Option<(String, String)> {
    let mut best = -1;
    let (mut key, mut phase) = (String::new(), String::new());
    for (k, r) in &s.prs {
        if r.note.number != number || path_base(&r.note.repo) != repo {
            continue;
        }
        let rank = if r.owner == session {
            2
        } else if r.links.contains_key(session) {
            1
        } else {
            0
        };
        if rank > best || rank == best && *k < key {
            best = rank;
            key = k.clone();
            phase = r.note.phase().to_string();
        }
    }
    (best >= 0).then_some((key, phase))
}

fn remote_next(s: &Inner, session: &str) -> Option<Tell> {
    for r in s.prs.values() {
        let Some(heard) = r.waiters.get(session) else {
            continue;
        };
        if r.owner == session {
            continue;
        }
        let mut t = Tell {
            session: session.to_string(),
            key: r.key(),
            problem: r.problem.clone(),
            done: r.remote_over(),
            remote: true,
            ..Tell::default()
        };
        if t.done {
            t.text = remote_finished(s, r);
            return Some(t);
        }
        if r.land && !r.problem.is_empty() && *heard != r.problem {
            t.text = remote_stalled(r);
            return Some(t);
        }
    }
    None
}

fn remote_told(s: &mut Inner, t: &Tell) -> Result<bool, Error> {
    let Some(r) = s.prs.get(&t.key) else {
        return Ok(false);
    };
    let Some(heard) = r.waiters.get(&t.session) else {
        return Ok(false);
    };
    if r.problem != t.problem || r.remote_over() != t.done || !t.done && *heard == t.problem {
        return Ok(false);
    }
    let key = r.key();
    if t.done {
        sqlr(s.db.execute(
            "DELETE FROM land_waiters WHERE key = ? AND session = ?",
            params![key, t.session],
        ))?;
        s.prs.get_mut(&key).unwrap().waiters.remove(&t.session);
        return Ok(true);
    }
    sqlr(s.db.execute(
        "UPDATE land_waiters SET heard = ? WHERE key = ? AND session = ?",
        params![t.problem, key, t.session],
    ))?;
    s.prs
        .get_mut(&key)
        .unwrap()
        .waiters
        .insert(t.session.clone(), t.problem.clone());
    Ok(true)
}

fn remote_notice(r: &Row, head: &str) -> Notice {
    let mut x = new_notice(head, &r.note.title, &r.note.url);
    if !r.owner.is_empty() {
        // The owner's session id is the waiting session's, not Nelson's (SO-12).
        x = x.claude("owner", &format!("session {}", code(&r.owner)));
    }
    x
}

fn remote_finished(_s: &Inner, r: &Row) -> String {
    if r.note.state != "merged" {
        return remote_notice(
            r,
            &format!(
                "Remote wait over: {} closed without landing",
                head_title(&r.note)
            ),
        )
        .text("state", &r.note.state)
        .to_string();
    }
    let mut x = remote_notice(
        r,
        &format!("Remote wait over: {} is live", head_title(&r.note)),
    );
    for a in r.delivery.carried(&r.note) {
        x = x.row(&a[0], &a[1]);
    }
    x.to_string()
}

fn remote_stalled(r: &Row) -> String {
    let waiting = if r.owner.is_empty() {
        "a session to hand it over and fix it"
    } else {
        "its owner's fix"
    };
    remote_notice(r, &format!("Remote wait stalled: {}", head_title(&r.note)))
        .text("stalled on", &problem_heading(&r.problem))
        .row("waiting for", waiting)
        .to_string()
}

/// A problem's first line, its bold heading unwrapped.
fn problem_heading(problem: &str) -> String {
    let line = strip_protocol::gostr::cut(problem.trim(), "\n").0;
    if let Some(h) = line.strip_prefix("**")
        && let Some(h) = h.strip_suffix("**")
    {
        return h.to_string();
    }
    line.to_string()
}

fn remote_hold(r: &Row) -> String {
    format!(
        "remote wait on {} #{}",
        path_base(&r.note.repo),
        r.note.number
    )
}

fn pending_for<'a>(s: &'a Inner, session: &str) -> Vec<&'a ApprovalRec> {
    let mut out: Vec<&ApprovalRec> = s
        .approvals
        .values()
        .filter(|a| a.session == session && a.pending())
        .collect();
    out.sort_by(|a, b| {
        a.filed
            .cmp(&b.filed)
            .then_with(|| a.a.key().cmp(&b.a.key()))
    });
    out
}

fn approval_hold(s: &Inner, session: &str) -> String {
    pending_for(s, session)
        .into_iter()
        .next()
        // The grant in words, never its kind's slug (SO-12).
        .map(|a| format!("{} approval", a.a.what()))
        .unwrap_or_default()
}

fn approval_post(a: &Approval, now: &gotime::Time) -> String {
    let mut x = Notice::headed(&format!("{} requested", a.what()))
        .text("reason", &a.reason)
        .row("request", &approval_link(a));
    if a.request_expires_at > 0 {
        x = x.row("lapses at", &clock_at(a.request_expires_at, now));
    }
    x.row("waiting for", "Nelson to approve or deny it")
        .to_string()
}

fn approval_link(a: &Approval) -> String {
    let mut name = a.what().to_string();
    if a.minutes > 0 {
        name += &format!(" for {} minutes", a.minutes);
    }
    link(&name, &a.approve_url)
}

fn approval_next(s: &Inner, session: &str, now: &gotime::Time) -> Option<Tell> {
    let mut first: Option<&ApprovalRec> = None;
    for a in s.approvals.values() {
        if a.session == session && !a.pending() && first.is_none_or(|f| a.filed < f.filed) {
            first = Some(a);
        }
    }
    let first = first?;
    Some(Tell {
        session: session.to_string(),
        text: grant_outcome(first, now),
        key: first.a.key(),
        approval: true,
        ..Tell::default()
    })
}

fn approval_told(s: &mut Inner, t: &Tell) -> Result<bool, Error> {
    let Some(a) = s.approvals.get(&t.key) else {
        return Ok(false);
    };
    if a.session != t.session || a.pending() {
        return Ok(false);
    }
    sqlr(s.db.execute(
        "DELETE FROM approvals WHERE kind = ? AND id = ?",
        params![a.a.kind, a.a.id],
    ))?;
    s.approvals.remove(&t.key);
    Ok(true)
}

/// What a session that chose to continue hears it will get.
pub const CONTINUE_LINE: &str = "strip-owner wakes this session once the PRs it named have all landed, with their release records together, and leaves their work package open. A PR it didn't name lands as any other, waking nobody.";

/// The one line a session hears of its request's decision.
/// What a session hears of its request's decision, which Nelson reads in the window as a
/// notice (SO-12): the grant and its decision as the heading, when it ends or lapsed and why
/// it was asked; what the session does with it, and that a request isn't filed again, are
/// the Claude rows. No request id, and not who decided: Nelson decides every request.
pub(crate) fn grant_outcome(a: &ApprovalRec, now: &gotime::Time) -> String {
    let (what, d) = (a.a.what(), &a.decision);
    let x = match d.status.as_str() {
        APPROVAL_APPROVED => {
            let mut x = Notice::headed(&format!("{what} approved"));
            if d.grant_expires_at > 0 {
                x = x.row("until", &clock_at(d.grant_expires_at, now));
            }
            x = x.text("reason", &a.a.reason);
            let x = if a.a.kind == strip_protocol::APPROVAL_AZURE {
                x.claude(
                    "next",
                    &(code("romaine-auth azure login") + " signs the Azure CLI in"),
                )
            } else if !a.a.scope.is_empty() {
                x.claude(
                    "grant",
                    "owner-guard lets this session's calls within it past while it lasts",
                )
            } else {
                x.claude("grant", "owner-guard lets this session past while it lasts")
            };
            return x.to_string();
        }
        APPROVAL_DENIED => Notice::headed(&format!("{what} denied")).text("reason", &a.a.reason),
        APPROVAL_REVOKED => Notice::headed(&format!("{what} revoked")).text("reason", &a.a.reason),
        APPROVAL_EXPIRED => {
            let mut x = Notice::headed(&format!("{what} request lapsed"));
            if a.a.request_expires_at > 0 {
                x = x.row("lapsed at", &clock_at(a.a.request_expires_at, now));
            }
            x.text("reason", &a.a.reason)
                .row("decision", "none, it lapsed undecided")
        }
        APPROVAL_GONE => Notice::headed(&format!("{what} request gone"))
            .text("reason", &a.a.reason)
            .row("decision", "none, auth no longer has the request"),
        _ => Notice::headed(&format!("{what} request ended"))
            .text("reason", &a.a.reason)
            .said("auth", &d.status),
    };
    x.claude("again", "strip-owner doesn't file it again")
        .to_string()
}

fn run(s: &Inner, repo: &str, number: i64) -> Result<(Run, bool), Error> {
    let got = s
        .db
        .query_row(
            "SELECT id, workflow, event, status, first, sha, seen, started, stopped FROM runs WHERE repo = ? AND number = ?",
            params![repo, number],
            |q| {
                Ok(Run {
                    repo: repo.to_string(),
                    number,
                    id: q.get(0)?,
                    workflow: q.get(1)?,
                    event: q.get(2)?,
                    status: q.get(3)?,
                    first: q.get(4)?,
                    sha: q.get(5)?,
                    seen: q.get(6)?,
                    started: q.get(7)?,
                    stopped: q.get(8)?,
                })
            },
        )
        .optional()
        .map_err(sql)?;
    Ok(match got {
        Some(r) => (r, true),
        None => (
            Run {
                repo: repo.to_string(),
                number,
                ..Run::default()
            },
            false,
        ),
    })
}

fn runs_from(s: &Inner) -> i64 {
    s.db.query_row(
        "SELECT value FROM stream_meta WHERE key = 'runs_from'",
        [],
        |q| q.get(0),
    )
    .unwrap_or((1i64 << 62) - 1)
}

fn runs_where(
    st: &Store,
    cond: &str,
    since: i64,
    args: &[&dyn rusqlite::ToSql],
) -> (Vec<Run>, bool) {
    let s = st.lock();
    let complete = runs_from(&s) <= since;
    let q = format!(
        "SELECT repo, number, id, workflow, event, status, first, sha, seen, started, stopped FROM runs WHERE {cond} ORDER BY number DESC"
    );
    let Ok(mut stmt) = s.db.prepare(&q) else {
        return (Vec::new(), false);
    };
    let rows = stmt.query_map(args, |q| {
        Ok(Run {
            repo: q.get(0)?,
            number: q.get(1)?,
            id: q.get(2)?,
            workflow: q.get(3)?,
            event: q.get(4)?,
            status: q.get(5)?,
            first: q.get(6)?,
            sha: q.get(7)?,
            seen: q.get(8)?,
            started: q.get(9)?,
            stopped: q.get(10)?,
        })
    });
    match rows.and_then(|r| r.collect::<Result<Vec<_>, _>>()) {
        Ok(v) => (v, complete),
        Err(_) => (Vec::new(), false),
    }
}
