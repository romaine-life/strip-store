//! integrity_windows_test.go, carried over: a copy of this test binary run at Low
//! integrity, as a Claude session's tools run, is answered only what a session's tools ask.

use super::*;
use crate::sys::{peer_level, process_level};
use crate::{Hooks, Server};
use std::sync::mpsc::channel;
use std::sync::{Arc, Mutex};
use strip_protocol::{LEVEL_LOW, LEVEL_MEDIUM, own_level};

/// Names the scenario a copy of this test binary runs at Low integrity.
const LOW_HELPER: &str = "RECORDS_LOW_HELPER";

/// The Low side of the tests below, run only by run_low.
#[test]
fn low_helper() {
    let Ok(scenario) = std::env::var(LOW_HELPER) else {
        return;
    };
    assert!(
        own_level() < LEVEL_MEDIUM,
        "the helper runs at {:#x}, not Low",
        own_level()
    );
    assert_eq!(scenario, "peer", "no scenario {scenario}");
    // What a session's tools ask is answered.
    let mut n: Option<Note> = None;
    if let Err(e) = strip_protocol::call("pr", "https://forgejo.romaine.life/o/r/pulls/1", &mut n) {
        panic!("a Low peer's PR read was refused: {e}");
    }
    let note = Note {
        host: "forgejo.romaine.life".into(),
        repo: "o/r".into(),
        number: 1,
        url: "https://forgejo.romaine.life/o/r/pulls/1".into(),
        state: "open".into(),
        head: "0123abc".into(),
        ..Note::default()
    };
    if let Err(e) = strip_protocol::call_discard("note", &note) {
        panic!("a Low peer's note was refused: {e}");
    }
    // What isn't, isn't.
    match strip_protocol::call_discard("stop", &None::<()>) {
        Err(e) if e.0.contains("Low integrity") => {}
        other => panic!("a Low peer's stop answered {other:?}"),
    }
    let bad = Note {
        repo: "o/r".into(),
        number: 1,
        head: "--upload-pack=calc".into(),
        ..Note::default()
    };
    match strip_protocol::call_discard("note", &bad) {
        Err(e) if e.0.contains("commit id") => {}
        other => panic!("a Low peer's note with an option for a head answered {other:?}"),
    }
}

/// Runs scenario in a copy of this test binary at Low integrity, with state as its
/// XDG_STATE_HOME; its failing fails the test. The caller holds ENV.
fn run_low(scenario: &str, state: &str) {
    use windows_sys::Win32::Foundation::{CloseHandle, HANDLE, WAIT_OBJECT_0};
    use windows_sys::Win32::Security::{
        CreateWellKnownSid, DuplicateTokenEx, SID_AND_ATTRIBUTES, SecurityImpersonation,
        SetTokenInformation, TOKEN_ADJUST_DEFAULT, TOKEN_ASSIGN_PRIMARY, TOKEN_DUPLICATE,
        TOKEN_MANDATORY_LABEL, TOKEN_QUERY, TokenIntegrityLevel, TokenPrimary, WinLowLabelSid,
    };
    use windows_sys::Win32::System::Threading::{
        CREATE_NO_WINDOW, CreateProcessAsUserW, GetCurrentProcess, GetExitCodeProcess, INFINITE,
        OpenProcessToken, PROCESS_INFORMATION, STARTUPINFOW, WaitForSingleObject,
    };
    // SAFETY: each call below is given buffers of the sizes it is told, every handle opened
    // is closed, and the environment is changed under ENV, which the caller holds.
    unsafe {
        let mut own: HANDLE = std::ptr::null_mut();
        assert_ne!(
            OpenProcessToken(
                GetCurrentProcess(),
                TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_ASSIGN_PRIMARY,
                &mut own
            ),
            0
        );
        let mut low: HANDLE = std::ptr::null_mut();
        assert_ne!(
            DuplicateTokenEx(
                own,
                0,
                std::ptr::null(),
                SecurityImpersonation,
                TokenPrimary,
                &mut low
            ),
            0
        );
        let mut sid = [0u8; 68];
        let mut n = sid.len() as u32;
        assert_ne!(
            CreateWellKnownSid(
                WinLowLabelSid,
                std::ptr::null_mut(),
                sid.as_mut_ptr().cast(),
                &mut n
            ),
            0
        );
        let label = TOKEN_MANDATORY_LABEL {
            Label: SID_AND_ATTRIBUTES {
                Sid: sid.as_mut_ptr().cast(),
                Attributes: 0x20, // SE_GROUP_INTEGRITY
            },
        };
        let size = std::mem::size_of::<TOKEN_MANDATORY_LABEL>() as u32 + n;
        assert_ne!(
            SetTokenInformation(
                low,
                TokenIntegrityLevel,
                (&label as *const TOKEN_MANDATORY_LABEL).cast(),
                size
            ),
            0
        );
        let exe = std::env::current_exe().unwrap();
        let line = format!(
            "\"{}\" --exact tests::integrity_test::low_helper --test-threads=1",
            exe.display()
        );
        let mut line: Vec<u16> = line.encode_utf16().chain([0]).collect();
        // The child takes this process's environment, with the scenario and its state.
        std::env::set_var(LOW_HELPER, scenario);
        std::env::set_var("XDG_STATE_HOME", state);
        let mut si: STARTUPINFOW = std::mem::zeroed();
        si.cb = std::mem::size_of::<STARTUPINFOW>() as u32;
        let mut pi: PROCESS_INFORMATION = std::mem::zeroed();
        let ok = CreateProcessAsUserW(
            low,
            std::ptr::null(),
            line.as_mut_ptr(),
            std::ptr::null(),
            std::ptr::null(),
            0,
            CREATE_NO_WINDOW,
            std::ptr::null(),
            std::ptr::null(),
            &si,
            &mut pi,
        );
        std::env::remove_var(LOW_HELPER);
        assert_ne!(
            ok,
            0,
            "starting the Low helper: {}",
            std::io::Error::last_os_error()
        );
        assert_eq!(WaitForSingleObject(pi.hProcess, INFINITE), WAIT_OBJECT_0);
        let mut code = 0u32;
        GetExitCodeProcess(pi.hProcess, &mut code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        CloseHandle(low);
        CloseHandle(own);
        assert_eq!(code, 0, "the Low helper's {scenario} failed");
    }
}

/// A Low peer reaches the labelled socket and is answered a session tool's requests, and
/// refused stop and a note whose head would be an option to git; a peer at Medium or above,
/// this test's own process when it is one, still stops the owner.
#[test]
fn a_low_peer_is_answered_only_what_sessions_ask() {
    if std::env::var(LOW_HELPER).is_ok() {
        return;
    }
    let _env = ENV.lock().unwrap_or_else(|e| e.into_inner());
    // A socket's path has a short limit.
    let base = Temp::new();
    // SAFETY: the tests that change the environment hold ENV.
    unsafe { std::env::set_var("XDG_STATE_HOME", &base.0) };
    std::fs::create_dir_all(strip_protocol::dir()).unwrap();
    let (s, _path, _t) = open();
    let (stopped_tx, stopped) = channel();
    let stopped_tx = Mutex::new(stopped_tx);
    let refused = Arc::new(Mutex::new(Vec::<String>::new()));
    let r = refused.clone();
    let hooks = Hooks {
        stop: Arc::new(move |_| {
            let _ = stopped_tx.lock().unwrap().send(());
        }),
        refused: Arc::new(move |(method, _)| r.lock().unwrap().push(method)),
        ..Hooks::default()
    };
    let server = Server::with_hooks(Arc::new(s), hooks);
    let l = Arc::new(crate::listen().unwrap());
    crate::label_socket().unwrap();
    let (sv, ll) = (server.clone(), l.clone());
    let serving = std::thread::spawn(move || sv.serve(&ll));

    run_low("peer", &base.0.to_string_lossy());
    assert!(stopped.try_recv().is_err(), "a Low peer stopped the owner");
    let got = refused.lock().unwrap().clone();
    assert_eq!(got, ["stop", "note"], "refused, want stop and the bad note");
    if own_level() >= LEVEL_MEDIUM {
        strip_protocol::call_discard("stop", &None::<()>).expect("a Medium peer's stop");
        assert!(
            stopped.try_recv().is_ok(),
            "a Medium peer's stop didn't reach the owner"
        );
    } // else run from a Low session: there is no Medium peer to be
    l.close();
    serving.join().unwrap().unwrap();
}

/// A peer whose level can't be read is Low: no such process, one that started after the
/// connection came (a reused id), or a connection with no socket to ask.
#[test]
fn an_unreadable_peer_is_low() {
    let now = jiff::Timestamp::now();
    // Windows' process ids are multiples of 4, so 1 is never one.
    assert_eq!(process_level(1, now), LEVEL_LOW, "no such process");
    let me = std::process::id();
    assert_eq!(
        process_level(me, jiff::Timestamp::UNIX_EPOCH),
        LEVEL_LOW,
        "a process started after its connection came"
    );
    assert_eq!(
        process_level(me, now),
        own_level(),
        "this process reads as other than its token says"
    );
    // A socket that isn't AF_UNIX has no peer process to ask for.
    let udp = socket2::Socket::new(socket2::Domain::IPV4, socket2::Type::DGRAM, None).unwrap();
    assert_eq!(peer_level(&udp, now), LEVEL_LOW, "a socket with no peer");
}
