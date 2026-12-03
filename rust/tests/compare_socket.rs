//! The socket round trip side by side with the Go (ATT-102): the same requests
//! (compare/socket_test.go's TestSocketCalls writes them) from a Go client and a Rust client
//! to a Go server and a Rust server, each on a fresh store and a socket of its own: the Go
//! client on the Go server and on the Rust server, the Rust client on both. Every answer
//! and what each server saw of holds and wakes is compared across the four. With no
//! `CMP_DIR` it returns at once; README.md says how to run it.

use gojson::RawMessage;
use serde_json::Value;
use std::path::{Path, PathBuf};
use std::process::{Child, Command};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use strip_store::*;

/// A child process killed by its handle if the test ends before it does.
struct Kill(Option<Child>);

impl Drop for Kill {
    fn drop(&mut self) {
        if let Some(mut c) = self.0.take() {
            let _ = c.kill();
            let _ = c.wait();
        }
    }
}

/// The Go comparison's test binary, run with env and its own XDG_STATE_HOME.
struct GoSide {
    exe: PathBuf,
    dir: String,
    noapps: PathBuf,
}

impl GoSide {
    fn command(&self, test: &str, socket: &str, state: &Path, out: &str) -> Command {
        let mut c = Command::new(&self.exe);
        c.args(["-test.run", &format!("^{test}$"), "-test.count=1"])
            .env("CMP_DIR", &self.dir)
            .env("CMP_SOCKET", socket)
            .env("CMP_OUT", out)
            .env("XDG_STATE_HOME", state)
            // No app registered and nothing on PATH: a failed dial can't start a real
            // strip-owner.
            .env("LOCALAPPDATA", &self.noapps)
            .env("PATH", &self.noapps);
        c
    }
    fn run(&self, test: &str, socket: &str, state: &Path, out: &str) {
        let o = self.command(test, socket, state, out).output().unwrap();
        assert!(
            o.status.success(),
            "{test} failed:\n{}{}",
            String::from_utf8_lossy(&o.stdout),
            String::from_utf8_lossy(&o.stderr)
        );
    }
}

fn read(path: &str) -> Value {
    serde_json::from_slice(&std::fs::read(path).unwrap()).unwrap()
}

fn write<T: serde::Serialize>(path: &str, v: &T) {
    std::fs::write(path, gojson::marshal(v).unwrap()).unwrap();
}

/// Points this process at state: its server listens there and its client dials there.
fn point_at(state: &Path) {
    // SAFETY: this test is alone in its binary, and its threads read the environment only
    // between these calls.
    unsafe { std::env::set_var("XDG_STATE_HOME", state) };
}

/// Waits until a server answers at state's socket.
fn wait_for_server(state: &Path) {
    let sock = state.join("strip-owner").join("owner.sock");
    let deadline = Instant::now() + Duration::from_secs(20);
    loop {
        if sock.exists() {
            let addr = socket2::SockAddr::unix(&sock).unwrap();
            let s =
                socket2::Socket::new(socket2::Domain::UNIX, socket2::Type::STREAM, None).unwrap();
            if s.connect(&addr).is_ok() {
                return;
            }
        }
        assert!(
            Instant::now() < deadline,
            "no server came up at {}",
            sock.display()
        );
        std::thread::sleep(Duration::from_millis(20));
    }
}

/// Serves a fresh store at state, as TestSocketServe does, until a client stops it, and
/// writes what the server saw to out.
fn rust_server(state: &Path, out: String) -> std::thread::JoinHandle<()> {
    point_at(state);
    let dir = state.join("strip-owner");
    std::fs::create_dir_all(&dir).unwrap();
    let store = Arc::new(Store::open(&dir.join("state.db").to_string_lossy()).unwrap());
    let seen = Arc::new(Mutex::new(Vec::<String>::new()));
    let listener = Arc::new(listen().unwrap());
    let server_cell: Arc<Mutex<Option<Arc<Server>>>> = Arc::new(Mutex::new(None));
    let drawn_at = jiff::Timestamp::from_second(1_780_000_000)
        .unwrap()
        .to_zoned(jiff::tz::TimeZone::system());
    let (s1, c1) = (seen.clone(), server_cell.clone());
    let check_hold = Arc::new(move |session: String| {
        let server = c1.lock().unwrap().clone().unwrap();
        let mut session = session;
        if let Some(held) = session.strip_suffix("-released").map(str::to_string) {
            let deadline = Instant::now() + Duration::from_secs(5);
            while !server.waiting(&held).is_empty() && Instant::now() < deadline {
                std::thread::sleep(Duration::from_millis(5));
            }
            session = held;
        }
        let line = format!(
            "check-hold {session}: waiting {}, held block {}",
            go_quote(&server.waiting(&session)),
            go_quote(&server.waiting_on(&session, &drawn_at))
        );
        s1.lock().unwrap().push(line);
    });
    let (s2, c2) = (seen.clone(), server_cell.clone());
    let hook_came = Arc::new(move |session: String| {
        s2.lock().unwrap().push(format!("hook came {session}"));
        let server = c2.lock().unwrap().clone().unwrap();
        let s = s2.clone();
        std::thread::spawn(move || {
            let deadline = Instant::now() + Duration::from_secs(5);
            while Instant::now() < deadline {
                if server
                    .wake_hook(&session, &format!("woken {session}"))
                    .is_ok()
                {
                    return;
                }
                std::thread::sleep(Duration::from_millis(5));
            }
            s.lock()
                .unwrap()
                .push(format!("the wake never went to {session}"));
        });
    });
    let (s3, l3) = (seen.clone(), listener.clone());
    let stop = Arc::new(move |_| {
        s3.lock().unwrap().push("stopped".into());
        l3.close();
    });
    let hooks = Hooks {
        check_hold,
        hook_came,
        stop,
        ..Hooks::default()
    };
    let server = Server::with_hooks(store, hooks);
    *server_cell.lock().unwrap() = Some(server.clone());
    std::thread::spawn(move || {
        server.serve(&listener).unwrap();
        *server_cell.lock().unwrap() = None;
        write(&out, &*seen.lock().unwrap());
    })
}

/// Go's `%q` of s, for the lines a server writes of what it saw.
fn go_quote(s: &str) -> String {
    let mut out = String::from("\"");
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\t' => out.push_str("\\t"),
            '\r' => out.push_str("\\r"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\x{:02x}", c as u32)),
            c => out.push(c),
        }
    }
    out.push('"');
    out
}

fn answer(out: &RawMessage, err: Result<(), strip_protocol::Error>) -> Vec<String> {
    let text = out
        .0
        .as_ref()
        .map(|j| String::from_utf8(j.to_bytes()).unwrap())
        .unwrap_or_default();
    vec![text, err.err().map(|e| e.0).unwrap_or_default()]
}

/// The Rust client: TestSocketClient's requests and script, its answers written to out.
fn rust_client(dir: &str, out: &str) {
    let calls_json = std::fs::read(format!("{dir}/calls.json")).unwrap();
    let calls: Vec<Value> = serde_json::from_slice(&calls_json).unwrap();
    let mut answers: Vec<Vec<String>> = Vec::new();
    for c in &calls {
        let method = c["method"].as_str().unwrap();
        let params = serde_json::to_vec(&c["params"]).unwrap();
        // The params as Go's client sends a json.RawMessage: its bytes, compacted.
        let params: RawMessage = gojson::unmarshal(&params).unwrap();
        let mut got = RawMessage::default();
        let err = strip_protocol::call(method, &params, &mut got);
        answers.push(answer(&got, err));
    }
    let none = RawMessage::default();
    let discard = |method: &str, session: &str| {
        let _ = strip_protocol::call_discard(method, session);
    };
    // Holds: one, then two at once, each let go.
    match strip_protocol::hold("s1", "pull-request watch o/r#1") {
        Ok(release) => {
            answers.push(answer(&none, Ok(())));
            discard("check-hold", "s1");
            release.release();
        }
        Err(e) => answers.push(answer(&none, Err(e))),
    }
    discard("check-hold", "s1-released");
    let first = strip_protocol::hold("s2", "wp wait AGT-1 AGT-2");
    let second = strip_protocol::hold("s2", "landing tool #2");
    answers.push(answer(
        &none,
        first.as_ref().map(|_| ()).map_err(Clone::clone),
    ));
    answers.push(answer(
        &none,
        second.as_ref().map(|_| ()).map_err(Clone::clone),
    ));
    discard("check-hold", "s2");
    if let Ok(r) = first {
        r.release();
    }
    if let Ok(r) = second {
        r.release();
    }
    discard("check-hold", "s2-released");
    // A wake: the server answers the hook as it comes.
    match strip_protocol::wait_wake("s3") {
        Ok(text) => answers.push(vec![text, String::new()]),
        Err(e) => answers.push(vec![String::new(), e.0]),
    }
    let mut stopped = RawMessage::default();
    let err = strip_protocol::call("stop", &None::<()>, &mut stopped);
    answers.push(answer(&stopped, err));
    write(out, &answers);
}

fn strings(v: &Value) -> Vec<String> {
    v.as_array()
        .map(|a| a.iter().map(|x| x.to_string()).collect())
        .unwrap_or_default()
}

/// Compares two runs' records, printing up to five differences; whether any differ.
fn compare(what: &str, a: &str, b: &str) -> usize {
    let (a, b) = (strings(&read(a)), strings(&read(b)));
    let mut differ = 0;
    for i in 0..a.len().max(b.len()) {
        let (x, y) = (a.get(i), b.get(i));
        if x != y {
            differ += 1;
            if differ <= 5 {
                println!("{what}, #{i}:\n  {x:?}\n  {y:?}");
            }
        }
    }
    println!("{what}: {} records, {differ} differ", a.len().max(b.len()));
    differ
}

#[test]
fn socket_round_trip_with_go() {
    let Ok(dir) = std::env::var("CMP_DIR") else {
        return;
    };
    if dir.is_empty() {
        return;
    }
    // The Go side, built once.
    let exe = PathBuf::from(&dir).join("compare.test.exe");
    let module = format!("{}/../compare", env!("CARGO_MANIFEST_DIR"));
    let built = Command::new("go")
        .args(["test", "-c", "-o"])
        .arg(&exe)
        .arg(".")
        .current_dir(&module)
        .env("GOFLAGS", "-p=2")
        .output()
        .unwrap();
    assert!(
        built.status.success(),
        "{}",
        String::from_utf8_lossy(&built.stderr)
    );
    // A socket's path has a short limit: the states go in a short folder of the system's.
    let base = std::env::temp_dir().join(format!("ssk{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&base);
    let noapps = base.join("noapps");
    std::fs::create_dir_all(&noapps).unwrap();
    // This process's client can't start a real strip-owner either.
    // SAFETY: nothing else in this binary runs yet.
    unsafe {
        std::env::set_var("LOCALAPPDATA", &noapps);
        std::env::set_var("PATH", &noapps);
    }
    assert!(
        strip_protocol::find("strip-owner").is_err(),
        "strip-owner is findable: a failed dial would start it"
    );
    let go = GoSide {
        exe,
        dir: dir.clone(),
        noapps: noapps.clone(),
    };
    go.run("TestSocketCalls", "calls", &base, "");
    let out = |name: &str| format!("{dir}/{name}.json");

    // The Go client on the Go server.
    let gg = base.join("gg");
    let mut server = Kill(Some(
        go.command("TestSocketServe", "serve", &gg, &out("gg-server"))
            .spawn()
            .unwrap(),
    ));
    wait_for_server(&gg);
    go.run("TestSocketClient", "client", &gg, &out("gg-client"));
    assert!(
        server.0.take().unwrap().wait().unwrap().success(),
        "the Go server failed"
    );

    // The Go client on the Rust server.
    let gr = base.join("gr");
    let serving = rust_server(&gr, out("gr-server"));
    go.run("TestSocketClient", "client", &gr, &out("gr-client"));
    serving.join().unwrap();

    // The Rust client on the Go server.
    let rg = base.join("rg");
    let mut server = Kill(Some(
        go.command("TestSocketServe", "serve", &rg, &out("rg-server"))
            .spawn()
            .unwrap(),
    ));
    wait_for_server(&rg);
    point_at(&rg);
    rust_client(&dir, &out("rg-client"));
    assert!(
        server.0.take().unwrap().wait().unwrap().success(),
        "the Go server failed"
    );

    // The Rust client on the Rust server.
    let rr = base.join("rr");
    let serving = rust_server(&rr, out("rr-server"));
    rust_client(&dir, &out("rr-client"));
    serving.join().unwrap();

    let _ = std::fs::remove_dir_all(&base);
    let differ = [
        compare(
            "Go client: Go server, Rust server",
            &out("gg-client"),
            &out("gr-client"),
        ),
        compare(
            "Rust client: Go server, Rust server",
            &out("rg-client"),
            &out("rr-client"),
        ),
        compare(
            "Go server: Go client, Rust client",
            &out("gg-client"),
            &out("rg-client"),
        ),
        compare(
            "Rust server: Go client, Rust client",
            &out("gr-client"),
            &out("rr-client"),
        ),
        compare(
            "Go client on Go server, Rust client on Rust server",
            &out("gg-client"),
            &out("rr-client"),
        ),
        compare(
            "what the server saw, Go client: Go, Rust",
            &out("gg-server"),
            &out("gr-server"),
        ),
        compare(
            "what the server saw, Rust client: Go, Rust",
            &out("rg-server"),
            &out("rr-server"),
        ),
        compare(
            "what the Go server saw: Go client, Rust client",
            &out("gg-server"),
            &out("rg-server"),
        ),
    ];
    assert!(differ.iter().all(|&d| d == 0), "{differ:?}");
}
