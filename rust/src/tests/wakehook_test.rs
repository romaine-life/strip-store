//! wakehook_test.go, carried over.

use super::land_test::landing_store;
use super::*;
use crate::{Hooks, Server};
use std::sync::mpsc::{Receiver, Sender, channel};
use std::sync::{Arc, MutexGuard};
use std::time::Duration;

/// A store's server on a socket of its own, as strip-owner serves it; the socket closes and
/// the serving ends when it drops.
struct Serving {
    server: Arc<Server>,
    listener: Arc<crate::Listener>,
    serving: Option<std::thread::JoinHandle<Result<(), crate::Error>>>,
    _env: MutexGuard<'static, ()>,
    _dirs: (Temp, Temp),
}

impl Drop for Serving {
    fn drop(&mut self) {
        self.listener.close();
        if let Some(h) = self.serving.take() {
            let _ = h.join();
        }
    }
}

fn serve_wakes(came: Sender<String>) -> Serving {
    let env = ENV.lock().unwrap_or_else(|e| e.into_inner());
    let base = Temp::new();
    // SAFETY: the tests that change the environment hold ENV.
    unsafe { std::env::set_var("XDG_STATE_HOME", &base.0) };
    std::fs::create_dir_all(strip_protocol::dir()).unwrap();
    let t = Temp::new();
    let store = Arc::new(landing_store(&t.join(&["state.db"])));
    let came = std::sync::Mutex::new(came);
    let hooks = Hooks {
        hook_came: Arc::new(move |session| {
            let _ = came.lock().unwrap().send(session);
        }),
        ..Hooks::default()
    };
    let server = Server::with_hooks(store, hooks);
    let listener = Arc::new(crate::listen().unwrap());
    let (sv, l) = (server.clone(), listener.clone());
    let serving = std::thread::spawn(move || sv.serve(&l));
    Serving {
        server,
        listener,
        serving: Some(serving),
        _env: env,
        _dirs: (base, t),
    }
}

/// Starts a pr-wake hook for session and waits until the server has it.
fn wait_hook(came: &Receiver<String>, session: &str) -> Receiver<String> {
    let (heard, hears) = channel();
    let s = session.to_string();
    std::thread::spawn(move || {
        let text = strip_protocol::wait_wake(&s).unwrap_or_else(|e| format!("error: {e}"));
        let _ = heard.send(text);
    });
    let got = came
        .recv_timeout(Duration::from_secs(5))
        .expect("the hook never came");
    assert_eq!(got, session, "hook came for another session");
    hears
}

/// A Claude in a tmux pane hears its wake through its waiting pr-wake hook; a newer hook
/// takes over from an older one, which ends with nothing, and with no hook waiting the wake
/// is refused, so strip-owner keeps it for the next.
#[test]
fn a_wake_goes_to_the_sessions_newest_hook() {
    let (tx, came) = channel();
    let s = serve_wakes(tx);
    assert!(
        s.server.wake_hook("one", "CI failed").is_err(),
        "a wake with no hook waiting went"
    );
    let older = wait_hook(&came, "one");
    let newer = wait_hook(&came, "one");
    let wait = Duration::from_secs(5);
    assert_eq!(
        older.recv_timeout(wait).unwrap(),
        "",
        "the older hook heard"
    );
    s.server.wake_hook("one", "CI failed").unwrap();
    assert_eq!(newer.recv_timeout(wait).unwrap(), "CI failed");
    assert!(
        s.server.wake_hook("one", "again").is_err(),
        "a wake went to a hook that had already heard"
    );
}
