//! The Go's tests, carried over, one file to one module.

mod account_test;
mod approval_test;
mod ask_test;
mod ciload_test;
mod commit_test;
mod deliver_test;
mod hold_test;
#[cfg(windows)]
mod integrity_test;
mod land_test;
mod lowpeer_test;
mod notice_test;
mod quietland_test;
mod store_test;
mod timing_test;
mod tocome_test;
mod wait_test;
mod wakehook_test;

use crate::Store;
use strip_protocol::Note;

/// Held by every test that changes the environment, which the test binary shares.
pub(crate) static ENV: std::sync::Mutex<()> = std::sync::Mutex::new(());

/// A temp folder of its own, removed when dropped.
pub(crate) struct Temp(pub std::path::PathBuf);

impl Temp {
    pub fn new() -> Temp {
        static N: std::sync::atomic::AtomicUsize = std::sync::atomic::AtomicUsize::new(0);
        let n = N.fetch_add(1, std::sync::atomic::Ordering::SeqCst);
        let p = std::env::temp_dir().join(format!("ss{}-{n}", std::process::id()));
        let _ = std::fs::remove_dir_all(&p);
        std::fs::create_dir_all(&p).unwrap();
        Temp(p)
    }
    pub fn join(&self, parts: &[&str]) -> String {
        let mut p = self.0.clone();
        for x in parts {
            p = p.join(x);
        }
        p.to_string_lossy().into_owned()
    }
}

impl Drop for Temp {
    fn drop(&mut self) {
        let _ = std::fs::remove_dir_all(&self.0);
    }
}

/// A store on a database of its own, and its path; the folder goes with the Temp.
pub(crate) fn open() -> (Store, String, Temp) {
    let t = Temp::new();
    let path = t.join(&["state.db"]);
    (Store::open(&path).unwrap(), path, t)
}

pub(crate) fn pr(session: &str, state: &str, updated: i64) -> Note {
    Note {
        host: "forge".into(),
        repo: "o/r".into(),
        number: 1,
        title: "T".into(),
        url: "https://x/1".into(),
        state: state.into(),
        detail: "d".into(),
        updated,
        pane: "%1".into(),
        session: session.into(),
        ..Note::default()
    }
}

pub(crate) fn write_json<T: serde::Serialize + ?Sized>(path: &str, v: &T) {
    std::fs::create_dir_all(std::path::Path::new(path).parent().unwrap()).unwrap();
    std::fs::write(path, gojson::marshal(v).unwrap()).unwrap();
}
