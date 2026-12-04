//! The records on disk and in memory: the Go's store.go, land.go, own.go, deliver.go,
//! wait.go, timing.go and the smaller record files, one function to one function. Every
//! change is written through to SQLite before it is answered, in the Go's tables and
//! columns, so a Go and a Rust strip-owner read each other's database.

use crate::Error;
use rusqlite::{Connection, OptionalExtension, params};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::sync::{Mutex, MutexGuard};
use strip_protocol::{
    AccountReading, CILoad, Check, Delivery, Note, StepToCome, Timing, new_notice,
};

/// A SQLite failure in the words of the Go's driver, modernc.org/sqlite: SQLite's text for
/// the code, then its message for the statement when that says more, then the code
/// ("constraint failed: NOT NULL constraint failed: account.reading (1299)").
pub(crate) fn sql(e: rusqlite::Error) -> Error {
    let rusqlite::Error::SqliteFailure(f, msg) = &e else {
        return Error(e.to_string());
    };
    let rc = f.extended_code;
    // SAFETY: sqlite3_errstr returns a static, NUL-terminated English string for any code.
    let text = unsafe { std::ffi::CStr::from_ptr(rusqlite::ffi::sqlite3_errstr(rc)) }
        .to_string_lossy()
        .into_owned();
    let busy = if rc == rusqlite::ffi::SQLITE_BUSY {
        " (SQLITE_BUSY)"
    } else {
        ""
    };
    Error(match msg {
        Some(m) if *m != text => format!("{text}: {m} ({rc}){busy}"),
        _ => format!("{text} ({rc}){busy}"),
    })
}

pub(crate) type Res<T> = Result<T, Error>;

pub(crate) const SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS prs (
	key TEXT PRIMARY KEY, host TEXT NOT NULL, repo TEXT NOT NULL, number INTEGER NOT NULL,
	title TEXT NOT NULL, url TEXT NOT NULL, state TEXT NOT NULL, detail TEXT NOT NULL,
	updated INTEGER NOT NULL, stale INTEGER NOT NULL);
CREATE TABLE IF NOT EXISTS links (
	key TEXT NOT NULL, session TEXT NOT NULL, pane TEXT NOT NULL, PRIMARY KEY (key, session));
CREATE TABLE IF NOT EXISTS history (
	session TEXT NOT NULL, updated INTEGER NOT NULL, state TEXT NOT NULL, detail TEXT NOT NULL,
	repo TEXT NOT NULL, number INTEGER NOT NULL, url TEXT NOT NULL);
CREATE INDEX IF NOT EXISTS history_session ON history (session);
CREATE TABLE IF NOT EXISTS conversations (id TEXT PRIMARY KEY, version INTEGER NOT NULL, state BLOB NOT NULL);";

const LAND_SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS landing (
	key TEXT PRIMARY KEY, problem TEXT NOT NULL, delivery TEXT NOT NULL DEFAULT '',
	problem_head TEXT NOT NULL DEFAULT '');
CREATE TABLE IF NOT EXISTS land_told (key TEXT NOT NULL, session TEXT NOT NULL, PRIMARY KEY (key, session));
CREATE TABLE IF NOT EXISTS land_continue_pr (key TEXT PRIMARY KEY);
CREATE TABLE IF NOT EXISTS land_order (key TEXT PRIMARY KEY, handed INTEGER NOT NULL);
DROP TABLE IF EXISTS land_alerts;";

const ASK_SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS ask (
	id INTEGER PRIMARY KEY AUTOINCREMENT, session TEXT NOT NULL, text TEXT NOT NULL);";

const TIMING_SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS timings (
	repo TEXT NOT NULL, name TEXT NOT NULL, source TEXT NOT NULL, seconds INTEGER NOT NULL,
	at INTEGER NOT NULL, PRIMARY KEY (repo, name, source));";

const ACCOUNT_SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS account (
	provider TEXT PRIMARY KEY, observed INTEGER NOT NULL, reading BLOB NOT NULL);";

const CURSOR_SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS stream_cursor (
	topic TEXT PRIMARY KEY, id TEXT NOT NULL, time INTEGER NOT NULL);";

const RUNS_SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS runs (
	repo TEXT NOT NULL, number INTEGER NOT NULL, id INTEGER NOT NULL, workflow TEXT NOT NULL,
	event TEXT NOT NULL, status TEXT NOT NULL, first TEXT NOT NULL, sha TEXT NOT NULL,
	seen INTEGER NOT NULL, started INTEGER NOT NULL, stopped INTEGER NOT NULL,
	PRIMARY KEY (repo, number));
CREATE INDEX IF NOT EXISTS runs_sha ON runs (repo, sha);
CREATE TABLE IF NOT EXISTS stream_meta (key TEXT PRIMARY KEY, value INTEGER NOT NULL);";

const CI_LOAD_SCHEMA: &str = "
CREATE TABLE IF NOT EXISTS ci_load (
	id INTEGER PRIMARY KEY CHECK (id = 1), reading BLOB NOT NULL);";

const WAIT_SCHEMA: &str = "CREATE TABLE IF NOT EXISTS land_waiters (
	key TEXT NOT NULL, session TEXT NOT NULL, heard TEXT NOT NULL DEFAULT '', PRIMARY KEY (key, session));";

const APPROVAL_SCHEMA: &str = "CREATE TABLE IF NOT EXISTS approvals (
	kind TEXT NOT NULL, id TEXT NOT NULL, session TEXT NOT NULL, approve_url TEXT NOT NULL,
	request_expires_at INTEGER NOT NULL, reason TEXT NOT NULL, minutes INTEGER NOT NULL,
	filed INTEGER NOT NULL, outcome TEXT NOT NULL DEFAULT '', decided_by TEXT NOT NULL DEFAULT '',
	grant_expires_at INTEGER NOT NULL DEFAULT 0, scope TEXT NOT NULL DEFAULT '', PRIMARY KEY (kind, id));";

const TICKET_SCHEMA: &str = "CREATE TABLE IF NOT EXISTS ticket_records (
	key TEXT PRIMARY KEY, ticket TEXT NOT NULL, text TEXT NOT NULL, close INTEGER NOT NULL,
	commented INTEGER NOT NULL DEFAULT 0);";

const OWN_SCHEMA: &str =
    "CREATE TABLE IF NOT EXISTS land_owner (key TEXT PRIMARY KEY, session TEXT NOT NULL);";

/// How many PR changes a conversation keeps, as many as the panel lists.
pub(crate) const HISTORY_KEPT: usize = 300;
/// How many recent times "usual" is the median of.
pub(crate) const TIMINGS_KEPT: usize = 20;
/// How many whole PRs make a repo's times worth trusting.
pub(crate) const TIMED_ENOUGH: usize = 5;

/// A PR's stages column.
#[derive(Clone, Debug, Default, PartialEq, Eq, serde::Serialize)]
pub(crate) struct StageTimes {
    #[serde(rename = "ciStarted", skip_serializing_if = "zero")]
    ci_started: i64,
    #[serde(rename = "ciFinished", skip_serializing_if = "zero")]
    ci_finished: i64,
    #[serde(rename = "merge", skip_serializing_if = "String::is_empty")]
    merge: String,
    #[serde(rename = "release", skip_serializing_if = "String::is_empty")]
    release: String,
    #[serde(rename = "releaseStarted", skip_serializing_if = "zero")]
    release_started: i64,
    #[serde(rename = "released", skip_serializing_if = "zero")]
    released: i64,
    #[serde(rename = "releaseRun", skip_serializing_if = "String::is_empty")]
    release_run: String,
}

fn zero(v: &i64) -> bool {
    *v == 0
}

gojson::go_struct! {
    struct StagesIn as "stripstore.stageTimes" {
        pub ci_started: i64 = "ciStarted" as "int64",
        pub ci_finished: i64 = "ciFinished" as "int64",
        pub merge: String = "merge" as "string",
        pub release: String = "release" as "string",
        pub release_started: i64 = "releaseStarted" as "int64",
        pub released: i64 = "released" as "int64",
        pub release_run: String = "releaseRun" as "string",
    }
}

pub(crate) fn stages_of(n: &Note) -> StageTimes {
    StageTimes {
        ci_started: n.ci_started,
        ci_finished: n.ci_finished,
        merge: n.merge.clone(),
        release: n.release.clone(),
        release_started: n.release_started,
        released: n.released,
        release_run: n.release_run.clone(),
    }
}

impl StageTimes {
    fn put(&self, n: &mut Note) {
        n.ci_started = self.ci_started;
        n.ci_finished = self.ci_finished;
        n.merge = self.merge.clone();
        n.release = self.release.clone();
        n.release_started = self.release_started;
        n.released = self.released;
        n.release_run = self.release_run.clone();
    }
}

/// One PR as the store holds it.
#[derive(Clone, Debug, Default)]
pub(crate) struct Row {
    pub note: Note,
    pub stale: bool,
    /// session to pane
    pub links: BTreeMap<String, String>,
    /// handed over: merge-queue or, on GitHub, strip-owner lands it
    pub land: bool,
    /// what stops it landing
    pub problem: String,
    /// the head problem was found on, "" for one about no head
    pub problem_head: String,
    /// the sessions that have heard problem, or that it finished
    pub told: BTreeSet<String>,
    /// when it was handed over, its place in the line
    pub handed: i64,
    /// the one session that hears its landing
    pub owner: String,
    /// the sessions waiting on it from outside, each with the problem it last heard
    pub waiters: BTreeMap<String, String>,
    /// how far a merged PR handed over has come since
    pub delivery: Delivery,
}

impl Row {
    pub(crate) fn key(&self) -> String {
        self.note.key()
    }
    pub(crate) fn done(&self) -> bool {
        self.note.done()
    }
    pub(crate) fn delivering(&self) -> bool {
        self.land && self.note.state == "merged" && self.delivery.open()
    }
    pub(crate) fn in_flight(&self) -> bool {
        self.land && (!self.done() || self.delivering())
    }
    pub(crate) fn hear(&mut self, session: &str) {
        self.told.insert(session.to_string());
    }
    /// r was handed over ahead of o.
    pub(crate) fn before(&self, o: &Row) -> bool {
        self.handed < o.handed || self.handed == o.handed && self.key() < o.key()
    }
    pub(crate) fn waits(&self, session: &str) -> bool {
        self.owner == session
            && self.land
            && self.problem.is_empty()
            && (!self.done() || self.delivering())
    }
    pub(crate) fn remote_over(&self) -> bool {
        self.note.state == "closed"
            || self.note.state == "merged" && self.land && self.delivery.done
    }
    pub(crate) fn remote_waits(&self, session: &str) -> bool {
        self.waiters.contains_key(session)
            && self.owner != session
            && self.problem.is_empty()
            && !self.remote_over()
    }
}

#[derive(Clone, Debug, Default)]
pub(crate) struct Conv {
    pub version: i64,
    pub state: Vec<u8>,
}

/// A grant a session asked for, as the store keeps it.
#[derive(Clone, Debug)]
pub(crate) struct ApprovalRec {
    pub a: crate::Approval,
    pub session: String,
    pub filed: i64,
    pub decision: crate::Decision,
}

impl ApprovalRec {
    pub(crate) fn pending(&self) -> bool {
        !self.decision.decided()
    }
}

/// The kind a request to go on after landing had before a session chose it itself
/// (ATC-295).
const APPROVAL_CONTINUE: &str = "continue";

/// The state in memory and the database, under the store's lock.
pub(crate) struct Inner {
    pub db: Connection,
    pub prs: BTreeMap<String, Row>,
    pub history: HashMap<String, Vec<Note>>,
    pub conversations: HashMap<String, Conv>,
    pub continues: BTreeSet<String>,
    pub timings: HashMap<String, Vec<Timing>>,
    pub accounts: HashMap<String, AccountReading>,
    pub ci_load: Option<CILoad>,
    pub approvals: BTreeMap<String, ApprovalRec>,
}

/// The state in memory, every change written through before it is answered.
pub struct Store {
    pub(crate) inner: Mutex<Inner>,
}

/// JSON as Go's json.Marshal writes it.
pub(crate) fn marshal<T: serde::Serialize + ?Sized>(v: &T) -> Res<String> {
    gojson::marshal(v)
        .map(|b| String::from_utf8(b).unwrap_or_default())
        .map_err(|e| Error(e.to_string()))
}

/// A list as Go writes a nil slice: null when empty.
pub(crate) fn marshal_list<T: serde::Serialize>(v: &[T]) -> Res<String> {
    if v.is_empty() {
        return Ok("null".to_string());
    }
    marshal(v)
}

pub(crate) fn unmarshal_into<T: gojson::Decode + Send>(b: &[u8], t: &mut T) -> Res<()> {
    gojson::unmarshal_into(b, t).map_err(|e| Error(e.to_string()))
}

/// Now, in this PC's zone as Go's time.Now has it.
pub(crate) fn now_local() -> gotime::Time {
    gotime::Time::now().local()
}

impl Store {
    /// Loads the database at path, making it the first time.
    pub fn open(path: &str) -> Res<Store> {
        Self::open_inner(path).map_err(|e| Error(format!("opening {path}: {e}")))
    }

    fn open_inner(path: &str) -> Res<Store> {
        let db = Connection::open(path).map_err(sql)?;
        db.pragma_update(None, "journal_mode", "WAL").map_err(sql)?;
        db.pragma_update(None, "synchronous", "NORMAL")
            .map_err(sql)?;
        db.busy_timeout(std::time::Duration::from_millis(5000))
            .map_err(sql)?;
        let mut s = Inner {
            db,
            prs: BTreeMap::new(),
            history: HashMap::new(),
            conversations: HashMap::new(),
            continues: BTreeSet::new(),
            timings: HashMap::new(),
            accounts: HashMap::new(),
            ci_load: None,
            approvals: BTreeMap::new(),
        };
        let all = [
            SCHEMA,
            LAND_SCHEMA,
            ASK_SCHEMA,
            TIMING_SCHEMA,
            ACCOUNT_SCHEMA,
            CURSOR_SCHEMA,
            RUNS_SCHEMA,
            CI_LOAD_SCHEMA,
            WAIT_SCHEMA,
            APPROVAL_SCHEMA,
            TICKET_SCHEMA,
        ]
        .concat();
        s.db.execute_batch(&all).map_err(sql)?;
        pr_columns(&s.db)?;
        approval_columns(&s.db)?;
        s.load()?;
        s.load_timings()?;
        s.load_landing()?;
        s.load_owners()?;
        s.load_waiters()?;
        s.load_approvals()?;
        s.take_session_continues()?;
        s.load_accounts()?;
        s.load_ci_load()?;
        Ok(Store {
            inner: Mutex::new(s),
        })
    }

    pub(crate) fn lock(&self) -> MutexGuard<'_, Inner> {
        self.inner.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Closes the database.
    pub fn close(self) -> Res<()> {
        let inner = self.inner.into_inner().unwrap_or_else(|e| e.into_inner());
        inner.db.close().map_err(|(_, e)| sql(e))
    }
}

/// Adds the scope an older database's approvals don't have (ATC-293): a request filed before
/// it is a full break-glass, Azure access or continue, none of which has one.
fn approval_columns(db: &Connection) -> Res<()> {
    let have: i64 = db
        .query_row(
            "SELECT COUNT(*) FROM pragma_table_info('approvals') WHERE name = 'scope'",
            [],
            |r| r.get(0),
        )
        .map_err(sql)?;
    if have == 0 {
        db.execute(
            "ALTER TABLE approvals ADD COLUMN scope TEXT NOT NULL DEFAULT ''",
            [],
        )
        .map_err(sql)?;
    }
    Ok(())
}

/// Adds what a database made before checks were kept doesn't have.
fn pr_columns(db: &Connection) -> Res<()> {
    let mut st = db
        .prepare("SELECT name FROM pragma_table_info('prs')")
        .map_err(sql)?;
    let have: Vec<String> = st
        .query_map([], |r| r.get(0))
        .map_err(sql)?
        .collect::<Result<_, _>>()
        .map_err(sql)?;
    for column in [
        "head TEXT NOT NULL DEFAULT ''",
        "checks TEXT NOT NULL DEFAULT ''",
        "opened INTEGER NOT NULL DEFAULT 0",
        "merged INTEGER NOT NULL DEFAULT 0",
        "stages TEXT NOT NULL DEFAULT ''",
        "queue TEXT NOT NULL DEFAULT ''",
        "ahead TEXT NOT NULL DEFAULT ''",
    ] {
        let name = column.split_whitespace().next().unwrap_or_default();
        if !have.iter().any(|h| h == name) {
            db.execute(&format!("ALTER TABLE prs ADD COLUMN {column}"), [])
                .map_err(sql)?;
        }
    }
    Ok(())
}

pub(crate) fn write_row(tx: &Connection, r: &Row) -> Res<()> {
    let checks = marshal_list(&r.note.checks)?;
    let stages = marshal(&stages_of(&r.note))?;
    let n = &r.note;
    tx.execute(
        "INSERT INTO prs (key, host, repo, number, title, url, state, detail, updated, stale, head, checks, opened, merged, stages, queue, ahead)
		VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
		ON CONFLICT (key) DO UPDATE SET title = excluded.title, url = excluded.url, state = excluded.state,
		detail = excluded.detail, updated = excluded.updated, stale = excluded.stale, head = excluded.head,
		checks = excluded.checks, opened = excluded.opened, merged = excluded.merged, stages = excluded.stages,
		queue = excluded.queue, ahead = excluded.ahead",
        params![
            r.key(),
            n.host,
            n.repo,
            n.number,
            n.title,
            n.url,
            n.state,
            n.detail,
            n.updated,
            r.stale,
            n.head,
            checks,
            n.opened,
            n.merged,
            stages,
            n.queue,
            n.ahead
        ],
    )
    .map_err(sql)?;
    Ok(())
}

pub(crate) fn write_link(tx: &Connection, key: &str, session: &str, pane: &str) -> Res<()> {
    tx.execute(
        "INSERT INTO links (key, session, pane) VALUES (?, ?, ?)
		ON CONFLICT (key, session) DO UPDATE SET pane = excluded.pane",
        params![key, session, pane],
    )
    .map_err(sql)?;
    Ok(())
}

pub(crate) fn write_history(tx: &Connection, session: &str, n: &Note) -> Res<()> {
    tx.execute(
        "INSERT INTO history (session, updated, state, detail, repo, number, url) VALUES (?, ?, ?, ?, ?, ?, ?)",
        params![session, n.updated, n.state, n.detail, n.repo, n.number, n.url],
    )
    .map_err(sql)?;
    Ok(())
}

pub(crate) fn trim_history(tx: &Connection, session: &str) -> Res<()> {
    tx.execute(
        "DELETE FROM history WHERE session = ? AND rowid NOT IN
		(SELECT rowid FROM history WHERE session = ? ORDER BY rowid DESC LIMIT ?)",
        params![session, session, HISTORY_KEPT as i64],
    )
    .map_err(sql)?;
    Ok(())
}

pub(crate) fn write_timings(tx: &Connection, times: &[Timing]) -> Res<()> {
    for t in times {
        tx.execute(
            "INSERT OR IGNORE INTO timings (repo, name, source, seconds, at) VALUES (?, ?, ?, ?, ?)",
            params![t.repo, t.name, t.source, t.seconds, t.at],
        )
        .map_err(sql)?;
        tx.execute(
            "DELETE FROM timings WHERE repo = ? AND name = ? AND rowid NOT IN
			(SELECT rowid FROM timings WHERE repo = ? AND name = ? ORDER BY at DESC LIMIT ?)",
            params![t.repo, t.name, t.repo, t.name, TIMINGS_KEPT as i64],
        )
        .map_err(sql)?;
    }
    Ok(())
}

pub(crate) fn write_owner(tx: &Connection, key: &str, session: &str) -> Res<()> {
    if session.is_empty() {
        tx.execute("DELETE FROM land_owner WHERE key = ?", params![key])
            .map_err(sql)?;
        return Ok(());
    }
    tx.execute(
        "INSERT INTO land_owner (key, session) VALUES (?, ?)
		ON CONFLICT (key) DO UPDATE SET session = excluded.session",
        params![key, session],
    )
    .map_err(sql)?;
    Ok(())
}

impl Inner {
    fn load(&mut self) -> Res<()> {
        {
            let mut st = self
                .db
                .prepare("SELECT host, repo, number, title, url, state, detail, updated, stale, head, checks, opened, merged, stages, queue, ahead FROM prs")
                .map_err(sql)?;
            let mut rows = st.query([]).map_err(sql)?;
            while let Some(q) = rows.next().map_err(sql)? {
                let mut r = Row::default();
                let n = &mut r.note;
                n.host = q.get(0).map_err(sql)?;
                n.repo = q.get(1).map_err(sql)?;
                n.number = q.get(2).map_err(sql)?;
                n.title = q.get(3).map_err(sql)?;
                n.url = q.get(4).map_err(sql)?;
                n.state = q.get(5).map_err(sql)?;
                n.detail = q.get(6).map_err(sql)?;
                n.updated = q.get(7).map_err(sql)?;
                r.stale = q.get(8).map_err(sql)?;
                let n = &mut r.note;
                n.head = q.get(9).map_err(sql)?;
                let checks: String = q.get(10).map_err(sql)?;
                n.opened = q.get(11).map_err(sql)?;
                n.merged = q.get(12).map_err(sql)?;
                let stages: String = q.get(13).map_err(sql)?;
                n.queue = q.get(14).map_err(sql)?;
                n.ahead = q.get(15).map_err(sql)?;
                if !checks.is_empty() {
                    unmarshal_into(checks.as_bytes(), &mut n.checks)?;
                }
                if !stages.is_empty() {
                    let mut st = StagesIn::default();
                    unmarshal_into(stages.as_bytes(), &mut st)?;
                    StageTimes {
                        ci_started: st.ci_started,
                        ci_finished: st.ci_finished,
                        merge: st.merge,
                        release: st.release,
                        release_started: st.release_started,
                        released: st.released,
                        release_run: st.release_run,
                    }
                    .put(n);
                }
                self.prs.insert(r.key(), r);
            }
        }
        {
            let mut st = self
                .db
                .prepare("SELECT key, session, pane FROM links")
                .map_err(sql)?;
            let mut rows = st.query([]).map_err(sql)?;
            while let Some(q) = rows.next().map_err(sql)? {
                let (key, session, pane): (String, String, String) = (
                    q.get(0).map_err(sql)?,
                    q.get(1).map_err(sql)?,
                    q.get(2).map_err(sql)?,
                );
                if let Some(r) = self.prs.get_mut(&key) {
                    r.links.insert(session, pane);
                }
            }
        }
        {
            let mut st = self
                .db
                .prepare("SELECT session, updated, state, detail, repo, number, url FROM history ORDER BY rowid")
                .map_err(sql)?;
            let mut rows = st.query([]).map_err(sql)?;
            while let Some(q) = rows.next().map_err(sql)? {
                let n = Note {
                    session: q.get(0).map_err(sql)?,
                    updated: q.get(1).map_err(sql)?,
                    state: q.get(2).map_err(sql)?,
                    detail: q.get(3).map_err(sql)?,
                    repo: q.get(4).map_err(sql)?,
                    number: q.get(5).map_err(sql)?,
                    url: q.get(6).map_err(sql)?,
                    ..Note::default()
                };
                self.history.entry(n.session.clone()).or_default().push(n);
            }
        }
        let mut st = self
            .db
            .prepare("SELECT id, version, state FROM conversations")
            .map_err(sql)?;
        let mut rows = st.query([]).map_err(sql)?;
        while let Some(q) = rows.next().map_err(sql)? {
            let id: String = q.get(0).map_err(sql)?;
            let c = Conv {
                version: q.get(1).map_err(sql)?,
                state: blob(q, 2)?,
            };
            self.conversations.insert(id, c);
        }
        Ok(())
    }

    fn load_timings(&mut self) -> Res<()> {
        let times: Vec<Timing> = {
            let mut st = self
                .db
                .prepare("SELECT repo, name, source, seconds, at FROM timings")
                .map_err(sql)?;
            st.query_map([], |q| {
                Ok(Timing {
                    repo: q.get(0)?,
                    name: q.get(1)?,
                    source: q.get(2)?,
                    seconds: q.get(3)?,
                    at: q.get(4)?,
                })
            })
            .map_err(sql)?
            .collect::<Result<_, _>>()
            .map_err(sql)?
        };
        for t in times {
            self.add_timing(t);
        }
        Ok(())
    }

    pub(crate) fn add_timing(&mut self, t: Timing) {
        let key = format!("{}\x00{}", t.repo, t.name);
        let list = self.timings.entry(key).or_default();
        if list.iter().any(|o| o.source == t.source) {
            return;
        }
        list.push(t);
        list.sort_by_key(|a| std::cmp::Reverse(a.at));
        list.truncate(TIMINGS_KEPT);
    }

    /// The median of name's recent times on repo, 0 with none.
    pub(crate) fn usual(&self, repo: &str, name: &str) -> i64 {
        let Some(list) = self.timings.get(&format!("{repo}\x00{name}")) else {
            return 0;
        };
        if list.is_empty() {
            return 0;
        }
        let mut seconds: Vec<i64> = list.iter().map(|t| t.seconds).collect();
        seconds.sort();
        seconds[seconds.len() / 2]
    }

    fn load_landing(&mut self) -> Res<()> {
        for column in ["delivery", "problem_head"] {
            let have: i64 = self
                .db
                .query_row(
                    "SELECT COUNT(*) FROM pragma_table_info('landing') WHERE name = ?",
                    params![column],
                    |r| r.get(0),
                )
                .map_err(sql)?;
            if have == 0 {
                self.db
                    .execute(
                        &format!(
                            "ALTER TABLE landing ADD COLUMN {column} TEXT NOT NULL DEFAULT ''"
                        ),
                        [],
                    )
                    .map_err(sql)?;
            }
        }
        let told_col: i64 = self
            .db
            .query_row(
                "SELECT COUNT(*) FROM pragma_table_info('landing') WHERE name = 'told'",
                [],
                |r| r.get(0),
            )
            .map_err(sql)?;
        if told_col != 0 {
            let tx = self.db.unchecked_transaction().map_err(sql)?;
            tx.execute(
                "INSERT OR IGNORE INTO land_told (key, session)
		SELECT landing.key, links.session FROM landing JOIN links ON links.key = landing.key WHERE landing.told != 0",
                [],
            )
            .map_err(sql)?;
            tx.execute("ALTER TABLE landing DROP COLUMN told", [])
                .map_err(sql)?;
            tx.commit().map_err(sql)?;
        }
        let landing: Vec<(String, String, String, String)> = {
            let mut st = self
                .db
                .prepare("SELECT key, problem, delivery, problem_head FROM landing")
                .map_err(sql)?;
            st.query_map([], |q| Ok((q.get(0)?, q.get(1)?, q.get(2)?, q.get(3)?)))
                .map_err(sql)?
                .collect::<Result<_, _>>()
                .map_err(sql)?
        };
        for (key, problem, delivery, head) in landing {
            if let Some(r) = self.prs.get_mut(&key) {
                r.land = true;
                r.problem = problem;
                r.problem_head = head;
                if !delivery.is_empty() {
                    unmarshal_into(delivery.as_bytes(), &mut r.delivery)?;
                } else if r.done() {
                    r.problem.clear();
                    r.problem_head.clear();
                    r.delivery.done = true;
                    let sessions: Vec<String> = r.links.keys().cloned().collect();
                    for s in sessions {
                        r.hear(&s);
                    }
                }
            }
        }
        for (key, session) in self.pairs("SELECT key, session FROM land_told")? {
            if let Some(r) = self.prs.get_mut(&key)
                && r.land
            {
                r.hear(&session);
            }
        }
        let order: Vec<(String, i64)> = {
            let mut st = self
                .db
                .prepare("SELECT key, handed FROM land_order")
                .map_err(sql)?;
            st.query_map([], |q| Ok((q.get(0)?, q.get(1)?)))
                .map_err(sql)?
                .collect::<Result<_, _>>()
                .map_err(sql)?
        };
        for (key, handed) in order {
            if let Some(r) = self.prs.get_mut(&key) {
                r.handed = handed;
            }
        }
        let continuing: Vec<String> = {
            let mut st = self
                .db
                .prepare("SELECT key FROM land_continue_pr")
                .map_err(sql)?;
            st.query_map([], |q| q.get(0))
                .map_err(sql)?
                .collect::<Result<_, _>>()
                .map_err(sql)?
        };
        self.continues.extend(continuing);
        Ok(())
    }

    fn pairs(&self, q: &str) -> Res<Vec<(String, String)>> {
        let mut st = self.db.prepare(q).map_err(sql)?;
        let v = st
            .query_map([], |q| Ok((q.get(0)?, q.get(1)?)))
            .map_err(sql)?
            .collect::<Result<_, _>>()
            .map_err(sql)?;
        Ok(v)
    }

    fn load_owners(&mut self) -> Res<()> {
        let have: i64 = self
            .db
            .query_row(
                "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = 'land_owner'",
                [],
                |r| r.get(0),
            )
            .map_err(sql)?;
        self.db.execute_batch(OWN_SCHEMA).map_err(sql)?;
        if have == 0 {
            self.first_owners()?;
        }
        for (key, session) in self.pairs("SELECT key, session FROM land_owner")? {
            if let Some(r) = self.prs.get_mut(&key) {
                r.owner = session;
            }
        }
        Ok(())
    }

    /// The owners of a database kept before PRs had one: whoever first handed each over.
    fn first_owners(&mut self) -> Res<()> {
        let mut handed: HashMap<String, String> = HashMap::new();
        for (session, url) in self
            .pairs("SELECT session, url FROM history WHERE detail = 'handed over' ORDER BY rowid")?
        {
            handed.entry(url).or_insert(session);
        }
        let tx = self.db.unchecked_transaction().map_err(sql)?;
        for (key, r) in &self.prs {
            if !r.land {
                continue;
            }
            let mut owner = handed.get(&r.note.url).cloned().unwrap_or_default();
            if !r.links.contains_key(&owner) {
                owner.clear();
            }
            if owner.is_empty() && r.links.len() == 1 {
                owner = r.links.keys().next().cloned().unwrap_or_default();
            }
            if !owner.is_empty() {
                write_owner(&tx, key, &owner)?;
            }
        }
        tx.commit().map_err(sql)
    }

    fn load_waiters(&mut self) -> Res<()> {
        let rows: Vec<(String, String, String)> = {
            let mut st = self
                .db
                .prepare("SELECT key, session, heard FROM land_waiters")
                .map_err(sql)?;
            st.query_map([], |q| Ok((q.get(0)?, q.get(1)?, q.get(2)?)))
                .map_err(sql)?
                .collect::<Result<_, _>>()
                .map_err(sql)?
        };
        for (key, session, heard) in rows {
            if let Some(r) = self.prs.get_mut(&key) {
                r.waiters.insert(session, heard);
            }
        }
        Ok(())
    }

    fn load_approvals(&mut self) -> Res<()> {
        let mut st = self
            .db
            .prepare("SELECT kind, id, session, approve_url, request_expires_at, reason, minutes, filed, outcome, decided_by, grant_expires_at, scope FROM approvals")
            .map_err(sql)?;
        let recs: Vec<ApprovalRec> = st
            .query_map([], |q| {
                Ok(ApprovalRec {
                    a: crate::Approval {
                        kind: q.get(0)?,
                        scope: q.get(11)?,
                        id: q.get(1)?,
                        approve_url: q.get(3)?,
                        request_expires_at: q.get(4)?,
                        reason: q.get(5)?,
                        minutes: q.get(6)?,
                    },
                    session: q.get(2)?,
                    filed: q.get(7)?,
                    decision: crate::Decision {
                        status: q.get(8)?,
                        decided_by: q.get(9)?,
                        grant_expires_at: q.get(10)?,
                    },
                })
            })
            .map_err(sql)?
            .collect::<Result<_, _>>()
            .map_err(sql)?;
        drop(st);
        for a in recs {
            if a.a.kind == APPROVAL_CONTINUE {
                // Kept from before a session chose it itself (ATC-295): one pending or
                // approved continues its session on each PR it has in flight (SES-465),
                // and every one goes, a refused one untold.
                if a.pending() || a.decision.status == crate::APPROVAL_APPROVED {
                    self.continue_in_flight(&a.session)?;
                }
                self.db
                    .execute(
                        "DELETE FROM approvals WHERE kind = ? AND id = ?",
                        params![a.a.kind, a.a.id],
                    )
                    .map_err(sql)?;
                continue;
            }
            self.approvals.insert(a.a.key(), a);
        }
        Ok(())
    }

    fn load_accounts(&mut self) -> Res<()> {
        let mut st = self
            .db
            .prepare("SELECT provider, observed, reading FROM account")
            .map_err(sql)?;
        let mut rows = st.query([]).map_err(sql)?;
        let mut got = Vec::new();
        while let Some(q) = rows.next().map_err(sql)? {
            let provider: String = q.get(0).map_err(sql)?;
            let observed: i64 = q.get(1).map_err(sql)?;
            let reading = blob(q, 2)?;
            got.push(AccountReading {
                provider,
                observed,
                reading: gojson::RawMessage(raw_json(&reading)),
            });
        }
        drop(rows);
        drop(st);
        for r in got {
            self.accounts.insert(r.provider.clone(), r);
        }
        Ok(())
    }

    fn load_ci_load(&mut self) -> Res<()> {
        let data: Option<Vec<u8>> = self
            .db
            .query_row("SELECT reading FROM ci_load WHERE id = 1", [], |q| {
                blob_raw(q, 0)
            })
            .optional()
            .map_err(sql)?;
        if let Some(data) = data {
            let mut l = CILoad::default();
            unmarshal_into(&data, &mut l)?;
            self.ci_load = Some(l);
        }
        Ok(())
    }

    /// A PR as a conversation's strip shows it.
    pub(crate) fn view(&self, r: &Row) -> Note {
        let mut n = self.noted(r);
        n.to_come = self.to_come(r, &n);
        n
    }

    /// view but for the steps to come.
    pub(crate) fn noted(&self, r: &Row) -> Note {
        let mut n = r.note.clone();
        let usual = |repo: &str, stage: &str| self.usual(repo, stage);
        n.usual = self.usual(&n.repo, strip_protocol::WHOLE_PR);
        n.usual_ci = self.usual(&n.repo, strip_protocol::STAGE_CI);
        n.usual_release = self.usual(&n.repo, strip_protocol::STAGE_RELEASE);
        n.usual_total = self.usual(&n.repo, strip_protocol::STAGE_TOTAL);
        if r.delivering() {
            n.delivery = r.delivery.doing(&usual);
            n.delivery_stage = r.delivery.stage();
            (
                n.delivery_step,
                n.delivery_subject,
                n.delivery_usual,
                n.delivery_late,
            ) = r.delivery.now(&usual);
        }
        n.delivered = r.land && r.note.state == "merged" && r.delivery.done;
        if r.land {
            n.problem = r.problem.clone();
        }
        let repo = n.repo.clone();
        for c in n.checks.iter_mut() {
            c.usual = self.usual(&repo, &c.name);
        }
        n
    }

    /// The steps the PR has still to go through (ATC-223).
    fn to_come(&self, r: &Row, n: &Note) -> Vec<StepToCome> {
        if n.delivered || n.state == "closed" {
            return Vec::new();
        }
        let mut last: Option<&Row> = None;
        for p in self.prs.values() {
            if std::ptr::eq(p, r)
                || p.note.host != r.note.host
                || p.note.repo != r.note.repo
                || p.note.commit() != r.note.commit()
                || !p.land
                || p.note.state != "merged"
                || !p.delivery.done
            {
                continue;
            }
            if last.is_none_or(|l| p.note.merged > l.note.merged) {
                last = Some(p);
            }
        }
        let Some(last) = last else {
            return Vec::new();
        };
        let usual = |repo: &str, stage: &str| self.usual(repo, stage);
        strip_protocol::steps_to_come(n, &r.delivery, &self.noted(last), &last.delivery, &usual)
    }

    pub(crate) fn remember(&mut self, session: &str, mut n: Note) {
        n.session = session.to_string();
        let list = self.history.entry(session.to_string()).or_default();
        list.push(n);
        if list.len() > HISTORY_KEPT {
            let cut = list.len() - HISTORY_KEPT;
            list.drain(..cut);
        }
    }

    pub(crate) fn write_landing(&self, r: &Row) -> Res<()> {
        let tx = self.db.unchecked_transaction().map_err(sql)?;
        tx.execute(
            "INSERT INTO landing (key, problem, problem_head) VALUES (?, ?, ?)
		ON CONFLICT (key) DO UPDATE SET problem = excluded.problem, problem_head = excluded.problem_head",
            params![r.key(), r.problem, r.problem_head],
        )
        .map_err(sql)?;
        tx.execute("DELETE FROM land_told WHERE key = ?", params![r.key()])
            .map_err(sql)?;
        for session in &r.told {
            tx.execute(
                "INSERT INTO land_told (key, session) VALUES (?, ?)",
                params![r.key(), session],
            )
            .map_err(sql)?;
        }
        tx.commit().map_err(sql)
    }

    pub(crate) fn write_delivery(&self, r: &Row) -> Res<()> {
        let data = marshal(&r.delivery)?;
        self.db
            .execute(
                "UPDATE landing SET delivery = ? WHERE key = ?",
                params![data, r.key()],
            )
            .map_err(sql)?;
        Ok(())
    }

    /// Marks the row at key for landing, the last in line, if it isn't already.
    pub(crate) fn mark(&mut self, key: &str) -> Res<()> {
        let Some(r) = self.prs.get_mut(key) else {
            return Ok(());
        };
        if r.land {
            return Ok(());
        }
        r.land = true;
        r.handed = now_nanos();
        let r = r.clone();
        self.db
            .execute(
                "INSERT OR REPLACE INTO land_order (key, handed) VALUES (?, ?)",
                params![r.key(), r.handed],
            )
            .map_err(sql)?;
        self.write_landing(&r)?;
        self.write_delivery(&r)
    }

    /// Takes the row at key for session if nobody owns it, and says whether it did.
    pub(crate) fn claim(&mut self, key: &str, session: &str) -> Res<bool> {
        let Some(r) = self.prs.get(key) else {
            return Ok(false);
        };
        if session.is_empty() || !r.owner.is_empty() {
            return Ok(false);
        }
        let tx = self.db.unchecked_transaction().map_err(sql)?;
        write_owner(&tx, key, session)?;
        tx.commit().map_err(sql)?;
        if let Some(r) = self.prs.get_mut(key) {
            r.owner = session.to_string();
        }
        Ok(true)
    }

    /// Records whether the session that owns the PR key names goes on once that PR lands:
    /// from its choosing to continue on it until the wake that tells it the PR landed.
    pub(crate) fn set_continue(&mut self, key: &str, on: bool) -> Res<()> {
        if on {
            self.db
                .execute(
                    "INSERT OR IGNORE INTO land_continue_pr (key) VALUES (?)",
                    params![key],
                )
                .map_err(sql)?;
            self.continues.insert(key.to_string());
        } else {
            self.db
                .execute("DELETE FROM land_continue_pr WHERE key = ?", params![key])
                .map_err(sql)?;
            self.continues.remove(key);
        }
        Ok(())
    }

    /// Has session continue on each PR it owns still in flight.
    pub(crate) fn continue_in_flight(&mut self, session: &str) -> Res<()> {
        let keys: Vec<String> = self
            .prs
            .values()
            .filter(|r| r.owner == session && r.in_flight())
            .map(|r| r.key())
            .collect();
        for key in keys {
            self.set_continue(&key, true)?;
        }
        Ok(())
    }

    /// Turns each continue kept from when a session chose it for all its PRs (ATC-295) into
    /// one on each PR that session still has in flight (SES-465), and drops the table that
    /// kept them. It runs once the PRs' owners are read.
    fn take_session_continues(&mut self) -> Res<()> {
        let n: i64 = self
            .db
            .query_row(
                "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'land_continue'",
                [],
                |q| q.get(0),
            )
            .map_err(sql)?;
        if n == 0 {
            return Ok(());
        }
        let sessions: Vec<String> = {
            let mut st = self
                .db
                .prepare("SELECT session FROM land_continue")
                .map_err(sql)?;
            st.query_map([], |q| q.get(0))
                .map_err(sql)?
                .collect::<Result<_, _>>()
                .map_err(sql)?
        };
        for session in sessions {
            self.continue_in_flight(&session)?;
        }
        self.db
            .execute("DROP TABLE land_continue", [])
            .map_err(sql)?;
        Ok(())
    }

    pub(crate) fn owns_in_flight(&self, session: &str) -> bool {
        self.prs
            .values()
            .any(|r| r.owner == session && r.in_flight())
    }

    /// What a session hears of a PR that has no more to do: delivered, or closed without
    /// landing.
    pub(crate) fn finished(&self, r: &Row) -> String {
        if r.note.state != "merged" {
            return new_notice("Closed without landing", &r.note.title, &r.note.url)
                .text("state", &r.note.state)
                .to_string();
        }
        let usual = |repo: &str, stage: &str| self.usual(repo, stage);
        r.delivery.post(&r.note, &usual, &now_local())
    }

    pub(crate) fn add_ticket_record(&self, r: &Row, keep_open: bool) -> Res<()> {
        self.db
            .execute(
                "INSERT INTO ticket_records (key, ticket, text, close) VALUES (?, ?, ?, ?)
		ON CONFLICT (key) DO UPDATE SET ticket = excluded.ticket, text = excluded.text, close = excluded.close, commented = 0",
                params![r.key(), r.delivery.ticket, ticket_text(&self.finished(r)), !keep_open],
            )
            .map_err(sql)?;
        Ok(())
    }

    /// Everything waiting for session, and the newest one's id; 0 for none.
    pub(crate) fn asks(&self, session: &str) -> Res<(String, i64)> {
        let mut st = self
            .db
            .prepare("SELECT id, text FROM ask WHERE session = ? ORDER BY id")
            .map_err(sql)?;
        let rows: Vec<(i64, String)> = st
            .query_map(params![session], |q| Ok((q.get(0)?, q.get(1)?)))
            .map_err(sql)?
            .collect::<Result<_, _>>()
            .map_err(sql)?;
        let last = rows.last().map_or(0, |r| r.0);
        Ok((
            rows.into_iter()
                .map(|r| r.1)
                .collect::<Vec<_>>()
                .join("\n\n"),
            last,
        ))
    }
}

/// A BLOB or TEXT column's bytes, as Go's Scan into []byte gives them.
fn blob(q: &rusqlite::Row, i: usize) -> Res<Vec<u8>> {
    blob_raw(q, i).map_err(sql)
}

fn blob_raw(q: &rusqlite::Row, i: usize) -> rusqlite::Result<Vec<u8>> {
    use rusqlite::types::ValueRef;
    Ok(match q.get_ref(i)? {
        ValueRef::Blob(b) => b.to_vec(),
        ValueRef::Text(t) => t.to_vec(),
        ValueRef::Null => Vec::new(),
        ValueRef::Integer(n) => n.to_string().into_bytes(),
        ValueRef::Real(f) => f.to_string().into_bytes(),
    })
}

/// Bytes kept as a json.RawMessage: none for none.
pub(crate) fn raw_json(b: &[u8]) -> Option<gojson::Json> {
    if b.is_empty() {
        return None;
    }
    gojson::Json::parse(b).ok()
}

pub(crate) fn now_nanos() -> i64 {
    gotime::Time::now().unix_nanos()
}

/// A release record as it goes on a work package: the post Nelson reads, without at-claude's
/// layout marks, a line holding only an HTML comment (Go's `(?m)^<!--.*-->\n?`). What follows
/// its for-claude line is the session's, so it stays off the work package (SO-12).
pub fn ticket_text(post: &str) -> String {
    let post = post
        .split_once(strip_protocol::FOR_CLAUDE)
        .map_or(post, |(before, _)| before);
    let mut out = String::with_capacity(post.len());
    let mut rest = post;
    loop {
        // rest is at a line's start here.
        let line_end = rest.find('\n').unwrap_or(rest.len());
        let line = &rest[..line_end];
        let mut matched = false;
        if line.starts_with("<!--")
            && let Some(i) = line[4..].rfind("-->")
        {
            let end = 4 + i + 3;
            matched = true;
            let after = &rest[end..];
            if let Some(next) = after.strip_prefix('\n') {
                rest = next;
                continue;
            }
            // What follows the comment on its line stays; the next match can only
            // begin at the next line.
            let tail_end = after.find('\n').map_or(after.len(), |i| i + 1);
            out.push_str(&after[..tail_end]);
            rest = &after[tail_end..];
        }
        if !matched {
            let take = (line_end + 1).min(rest.len());
            out.push_str(&rest[..take]);
            rest = &rest[take..];
        }
        if rest.is_empty() {
            break;
        }
    }
    out.trim().to_string()
}

/// Checks as the strip shows them: whether any is in the list, by Go's slices.Equal.
pub(crate) fn checks_equal(a: &[Check], b: &[Check]) -> bool {
    a == b
}
