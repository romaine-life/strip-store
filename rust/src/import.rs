//! Moving the files kept before the store (pr-strip, tmux-strip) into it: the Go's import.go.

use crate::store::*;
use crate::{Error, Store};
use gojson::Json;
use rusqlite::params;
use std::collections::{BTreeMap, HashMap};
use strip_protocol::Note;
use strip_protocol::gopath;

/// The *.json files in dir, sorted, as Go's filepath.Glob gives them.
fn glob(dir: &str, ext: &str) -> Vec<String> {
    let Ok(entries) = std::fs::read_dir(dir) else {
        return Vec::new();
    };
    let mut names: Vec<String> = entries
        .flatten()
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| n.ends_with(ext))
        .collect();
    names.sort();
    names
        .into_iter()
        .map(|n| gopath::join(&[dir, &n]))
        .collect()
}

fn base_name(p: &str) -> String {
    let i = p.rfind(['/', '\\']).map_or(0, |i| i + 1);
    p[i..].to_string()
}

impl Store {
    /// Moves what pr-strip and tmux-strip kept in files under base into the store, then
    /// removes their folders.
    pub fn import(&self, base: &str) -> Result<(), Error> {
        let pr_dir = gopath::join(&[base, "pr-strip"]);
        let strip_dir = gopath::join(&[base, "tmux-strip"]);
        let mut s = self.lock();
        let mut urls: HashMap<String, String> = HashMap::new();
        let mut added: BTreeMap<String, Row> = BTreeMap::new();
        let mut kept: HashMap<String, Vec<Note>> = HashMap::new();
        let mut saved: HashMap<String, Conv> = HashMap::new();
        {
            let tx = s.db.unchecked_transaction().map_err(sql)?;
            for f in glob(&pr_dir, ".json") {
                let Ok(data) = std::fs::read(&f) else {
                    continue;
                };
                let Ok(n) = gojson::unmarshal::<Note>(&data) else {
                    continue;
                };
                if n.url.is_empty() {
                    continue;
                }
                urls.insert(base_name(&f), n.url.clone());
                let key = n.key();
                if n.session.is_empty() || s.prs.contains_key(&key) || added.contains_key(&key) {
                    continue;
                }
                let mut r = Row {
                    stale: !n.done(),
                    links: BTreeMap::from([(n.session.clone(), n.pane.clone())]),
                    note: n.clone(),
                    ..Row::default()
                };
                r.note.session.clear();
                r.note.pane.clear();
                write_row(&tx, &r)?;
                write_link(&tx, &key, &n.session, &n.pane)?;
                added.insert(key, r);
            }
            for f in glob(&gopath::join(&[&pr_dir, "history"]), ".jsonl") {
                let name = base_name(&f);
                let session = name.strip_suffix(".jsonl").unwrap_or(&name).to_string();
                if s.history.get(&session).is_some_and(|h| !h.is_empty()) {
                    continue;
                }
                let mut list = read_history(&f)?;
                if list.len() > HISTORY_KEPT {
                    list.drain(..list.len() - HISTORY_KEPT);
                }
                for n in list.iter_mut() {
                    n.session = session.clone();
                    write_history(&tx, &session, n)?;
                }
                kept.insert(session, list);
            }
            for f in glob(&strip_dir, ".json") {
                let name = base_name(&f);
                let id = name.strip_suffix(".json").unwrap_or(&name).to_string();
                if id.starts_with('.') || s.conversations.get(&id).is_some_and(|c| c.version != 0) {
                    continue;
                }
                let state = std::fs::read(&f).map_err(|e| Error(e.to_string()))?;
                if Json::parse(&state).is_err() {
                    continue;
                }
                let state = named_by_url(&state, &urls).map_err(|e| Error(format!("{f}: {e}")))?;
                tx.execute(
                    "INSERT INTO conversations (id, version, state) VALUES (?, ?, ?)",
                    params![id, 1i64, state],
                )
                .map_err(sql)?;
                saved.insert(id, Conv { version: 1, state });
            }
            tx.commit().map_err(sql)?;
        }
        s.prs.extend(added);
        s.history.extend(kept);
        s.conversations.extend(saved);
        for d in [&pr_dir, &strip_dir] {
            match std::fs::remove_dir_all(d) {
                Ok(()) => {}
                Err(e) if e.kind() == std::io::ErrorKind::NotFound => {}
                Err(e) => return Err(Error(e.to_string())),
            }
        }
        Ok(())
    }
}

/// A history file's notes, each line one, skipping any that doesn't read or has no URL.
fn read_history(path: &str) -> Result<Vec<Note>, Error> {
    let data = std::fs::read(path).map_err(|e| Error(e.to_string()))?;
    let mut list = Vec::new();
    for line in data.split(|b| *b == b'\n') {
        let line = line.strip_suffix(b"\r").unwrap_or(line);
        if line.len() > 1024 * 1024 {
            return Err(Error("bufio.Scanner: token too long".to_string()));
        }
        if let Ok(n) = gojson::unmarshal::<Note>(line)
            && !n.url.is_empty()
        {
            list.push(n);
        }
    }
    Ok(list)
}

/// A strip state whose cleared rows are named by their PR's URL, not its file's name.
fn named_by_url(state: &[u8], urls: &HashMap<String, String>) -> Result<Vec<u8>, String> {
    let mut fields: BTreeMap<String, Json> = gojson::unmarshal(state).map_err(|e| e.to_string())?;
    let Some(raw) = fields.get("cleared") else {
        return Ok(state.to_vec());
    };
    // None is Go's nil map, from "cleared": null, which stays null.
    let Ok(mut cleared) = gojson::unmarshal::<Option<BTreeMap<String, i64>>>(&raw.to_bytes())
    else {
        return Ok(state.to_vec());
    };
    if let Some(cleared) = cleared.as_mut() {
        let names: Vec<String> = cleared.keys().cloned().collect();
        for name in names {
            if let Some(url) = urls.get(&name).filter(|u| !u.is_empty()) {
                let at = cleared.remove(&name).unwrap_or(0);
                let held = cleared.get(url).copied().unwrap_or(0);
                cleared.insert(url.clone(), held.max(at));
            }
        }
    }
    let raw = gojson::marshal(&cleared).map_err(|e| e.to_string())?;
    fields.insert(
        "cleared".to_string(),
        Json::parse(&raw).map_err(|e| e.to_string())?,
    );
    gojson::marshal(&fields).map_err(|e| e.to_string())
}
