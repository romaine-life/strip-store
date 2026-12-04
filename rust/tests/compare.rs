//! The crate side by side with the Go package (ATT-102). The Go's TestCompareStore
//! (compare/compare_test.go) writes a sequence of operations into `CMP_DIR` with every
//! answer its store gave and its final state. This runs the same operations on a Rust store
//! and compares every answer; reads the Go's database and compares what it finds with what
//! the Go found; then, with its own store still open, runs the Go's TestCompareRead on the
//! Rust's database, which reads it and writes to it, and compares the Go's reading with its
//! own and finds the Go's write. With no `CMP_DIR` it returns at once.

use serde_json::Value;
use strip_protocol::{CILoad, Delivery, Note, RunEvent, Timing};
use strip_store::*;

gojson::go_struct! {
    struct Op as "compare.Op" {
        pub op: String = "op" as "string",
        pub note: Note = "note" as "records.Note",
        pub session: String = "session" as "string",
        pub to: String = "to" as "string",
        pub text: String = "text" as "string",
        pub head: String = "head" as "string",
        pub n: i64 = "n" as "int64",
        pub d: Delivery = "d" as "records.Delivery",
        pub timings: Vec<Timing> = "timings" as "[]records.Timing",
        pub load: CILoad = "load" as "records.CILoad",
        pub run: RunEvent = "run" as "records.RunEvent",
        pub a: Approval = "a" as "stripstore.Approval",
        pub dec: Decision = "dec" as "stripstore.Decision",
    }
}

const SESSIONS: [&str; 3] = ["s1", "s2", "s3"];
const BASE: i64 = 1_780_000_000;

fn js<T: serde::Serialize + ?Sized>(v: &T) -> String {
    String::from_utf8(gojson::marshal(v).unwrap()).unwrap()
}

/// A Go struct embedding a Note, then fields of its own: the Note's JSON with them added.
fn with_fields(n: &Note, fields: &[(&str, String)]) -> String {
    let mut s = js(n);
    s.pop();
    for (k, v) in fields {
        s.push_str(&format!(",\"{k}\":{v}"));
    }
    s.push('}');
    s
}

fn list(v: Vec<String>) -> String {
    if v.is_empty() {
        "null".into()
    } else {
        format!("[{}]", v.join(","))
    }
}

fn err_text<T>(r: &Result<T, Error>) -> String {
    r.as_ref().err().map(|e| e.0.clone()).unwrap_or_default()
}

fn run_js(r: &Run) -> String {
    format!(
        r#"{{"Repo":{},"Number":{},"ID":{},"Workflow":{},"Event":{},"Status":{},"First":{},"SHA":{},"Seen":{},"Started":{},"Stopped":{}}}"#,
        js(&r.repo),
        r.number,
        r.id,
        js(&r.workflow),
        js(&r.event),
        js(&r.status),
        js(&r.first),
        js(&r.sha),
        r.seen,
        r.started,
        r.stopped
    )
}

fn notes(i: usize) -> Note {
    let repo = ["o/r", "o/tool", "o/home"][i];
    Note {
        host: "h".into(),
        repo: repo.into(),
        number: i as i64 + 1,
        title: format!("PR {} [x]", i + 1),
        url: format!("https://h/{repo}/pulls/{}", i + 1),
        ..Note::default()
    }
}

fn apply(s: &Store, op: &Op, pending: &mut Vec<Approval>) -> Vec<String> {
    let e = |r: Result<(), Error>| vec![err_text(&r)];
    match op.op.as_str() {
        "note" => {
            let r = s.note(op.note.clone());
            vec![r.as_ref().is_ok_and(|c| *c).to_string(), err_text(&r)]
        }
        "hand" => e(s.hand(&op.note)),
        "own" => e(s.own(&op.note, &op.session)),
        "trouble" => {
            let r = s.trouble(&op.note, &op.text, &op.head);
            vec![r.as_ref().is_ok_and(|c| *c).to_string(), err_text(&r)]
        }
        "moot" => {
            let r = s.moot(&op.note, &op.head);
            vec![r.as_ref().is_ok_and(|c| *c).to_string(), err_text(&r)]
        }
        "deliver" => {
            let r = s.deliver(&op.note, op.d.clone(), &op.text);
            vec![r.as_ref().is_ok_and(|c| *c).to_string(), err_text(&r)]
        }
        "save" => {
            let r = s.save(&format!("c-{}", op.session), op.n, Some(op.text.as_bytes()));
            vec![r.as_ref().is_ok_and(|c| *c).to_string(), err_text(&r)]
        }
        "stale" => e(s.set_stale(&op.note, op.note.state != "merged")),
        "timings" => e(s.add_timings(&op.timings)),
        "ask" => e(s.ask(&op.session, &op.text)),
        "take" => match s.next(&op.session) {
            Err(err) => vec!["false".into(), err.0],
            Ok(None) => vec!["false".into(), String::new()],
            Ok(Some(t)) => {
                let told = s.told(&t);
                vec![
                    "true".into(),
                    t.text.clone(),
                    t.key().to_string(),
                    told.as_ref().is_ok_and(|c| *c).to_string(),
                    err_text(&told),
                ]
            }
        },
        "wait" => e(s.wait(&op.note, &op.session)),
        "follow" => {
            let r = s.follow_waited(&op.note);
            vec![r.as_ref().is_ok_and(|c| *c).to_string(), err_text(&r)]
        }
        "approval" => {
            let r = s.add_approval(&op.session, op.a.clone(), op.n);
            if r.is_ok() {
                pending.push(op.a.clone());
            }
            e(r)
        }
        "continue" => {
            let r = s.choose_continue(&op.session, &op.note);
            vec![r.clone().unwrap_or_default(), err_text(&r)]
        }
        "decide" => match pending.last() {
            None => vec!["none".into()],
            Some(a) => {
                let r = s.decide(a, op.dec.clone());
                vec![r.as_ref().is_ok_and(|c| *c).to_string(), err_text(&r)]
            }
        },
        "run" => {
            let r = s.put_run(&op.note.repo, &op.head, &op.run, op.n);
            vec![
                r.as_ref()
                    .map(run_js)
                    .unwrap_or_else(|_| run_js(&Run::default())),
                err_text(&r),
            ]
        }
        "ciload" => e(s.set_ci_load(op.load.clone())),
        "cursor" => {
            if op.n % 3 == 0 {
                e(s.drop_cursor(&op.text))
            } else {
                e(s.set_cursor(
                    &op.text,
                    &Cursor {
                        id: op.n.to_string(),
                        time: op.n,
                    },
                ))
            }
        }
        other => vec![format!("no op {other}")],
    }
}

fn view(s: &Store) -> Vec<String> {
    let mut out = Vec::new();
    let now = gotime::Time::unix(BASE + 86400, 0).local();
    for (i, session) in SESSIONS.iter().enumerate() {
        let mut c = s.conversation(&format!("c-{session}"), session);
        if let Some(prs) = c.prs.as_mut() {
            prs.sort_by(|a, b| {
                b.updated
                    .cmp(&a.updated)
                    .then_with(|| a.key().cmp(&b.key()))
            });
        }
        let problems: Vec<String> = s
            .problems(session)
            .iter()
            .map(|p| with_fields(&p.note, &[("Head", js(&p.head))]))
            .collect();
        out.push(js(&c));
        out.push(s.waiting(session));
        out.push(list(problems));
        out.push(s.window_approval(session));
        out.push(s.continues(&notes(i)).to_string());
        let phases: Vec<String> = s
            .waiting_phases(session)
            .iter()
            .map(|(k, v)| format!("{k}={v}"))
            .collect();
        out.push(phases.join(","));
        for i in 0..3 {
            let mut n = notes(i);
            for repo in ["o/r", "o/tool", "o/home"] {
                n.repo = repo.into();
                n.url = format!("https://h/{repo}/pulls/{}", i + 1);
                if !s.landing(&n)
                    && s.owner(&n).is_empty()
                    && !s.is_delivering(&n)
                    && s.problem(&n).is_empty()
                {
                    continue;
                }
                let (who, post) = s.show_for(&n);
                out.extend([
                    n.key(),
                    s.landing(&n).to_string(),
                    s.owner(&n),
                    s.is_delivering(&n).to_string(),
                    s.problem(&n),
                    s.front(&n).to_string(),
                    s.alert_for(&n),
                    who,
                    post,
                    s.quiet(&n.key()).to_string(),
                    s.remote_over(&n, session).to_string(),
                    s.hold_post(&n.key(), false, None, &now),
                ]);
            }
        }
    }
    let mut open: Vec<String> = s
        .unfinished()
        .into_iter()
        .map(|mut o| {
            o.sessions.sort();
            let sessions = if o.sessions.is_empty() {
                "null".to_string()
            } else {
                js(&o.sessions)
            };
            with_fields(
                &o.note,
                &[
                    ("Stale", o.stale.to_string()),
                    ("Land", o.land.to_string()),
                    ("Sessions", sessions),
                ],
            )
        })
        .collect();
    open.sort();
    let mut flying: Vec<String> = s.in_flight().iter().map(Note::key).collect();
    flying.sort();
    let mut delivering: Vec<String> = s
        .delivering()
        .iter()
        .map(|d| format!("{} {}", d.note.key(), js(&d.delivery)))
        .collect();
    delivering.sort();
    let tickets = s.ticket_records();
    let tickets_js = match &tickets {
        Ok(t) => list(
            t.iter()
                .map(|t| {
                    format!(
                        r#"{{"Key":{},"Ticket":{},"Text":{},"Close":{},"Commented":{}}}"#,
                        js(&t.key),
                        js(&t.ticket),
                        js(&t.text),
                        t.close,
                        t.commented
                    )
                })
                .collect(),
        ),
        Err(_) => "null".into(),
    };
    let pending = list(
        s.pending_approvals()
            .iter()
            .map(|p| {
                let a = js(&p.approval);
                format!(r#"{{"Session":{},{}"#, js(&p.session), &a[1..])
            })
            .collect(),
    );
    out.extend([
        open.join("\n"),
        flying.join(","),
        delivering.join("\n"),
        tickets_js,
        err_text(&tickets),
        pending,
    ]);
    for repo in ["o/r", "o/tool", "o/home"] {
        let (runs, complete) = s.runs_on(repo, "aaaaaaa", 0);
        let (of, of_complete) = s.runs_of(repo, "ci.yml", 0);
        out.extend([
            list(runs.iter().map(run_js).collect()),
            complete.to_string(),
            list(of.iter().map(run_js).collect()),
            of_complete.to_string(),
            s.timed(repo).to_string(),
            format!(
                "{} {} {}",
                s.usual(repo, ""),
                s.usual(repo, "@ci"),
                s.usual(repo, "ci / a")
            ),
        ]);
    }
    for topic in ["pr-events", "activity"] {
        let c = s.cursor(topic);
        out.push(js(&c.clone().unwrap_or_default()));
        out.push(c.is_some().to_string());
    }
    let l = s.ci_load();
    out.push(js(&l.clone().unwrap_or_default()));
    out.push(l.is_some().to_string());
    let states: Vec<String> = s
        .states()
        .iter()
        .map(|(id, st)| format!("{id}={}", String::from_utf8_lossy(st)))
        .collect();
    out.push(states.join(","));
    out
}

fn strings(v: &Value) -> Vec<String> {
    v.as_array()
        .unwrap()
        .iter()
        .map(|x| x.as_str().unwrap().to_string())
        .collect()
}

fn diff(what: &str, go: &[String], rust: &[String], shown: &mut usize) -> bool {
    if go == rust {
        return false;
    }
    if *shown < 12 {
        *shown += 1;
        println!("DIFF {what}: {} go answers, {} rust", go.len(), rust.len());
        for (i, (g, r)) in go.iter().zip(rust.iter()).enumerate() {
            if g != r {
                let at = g.chars().zip(r.chars()).take_while(|(a, b)| a == b).count();
                let from = at.saturating_sub(60);
                println!(
                    "  [{i}] at char {at}\n    go:   {:?}\n    rust: {:?}",
                    g.chars().skip(from).take(240).collect::<String>(),
                    r.chars().skip(from).take(240).collect::<String>()
                );
            }
        }
    }
    true
}

#[test]
fn compare_with_go() {
    let Ok(dir) = std::env::var("CMP_DIR") else {
        return;
    };
    if dir.is_empty() {
        return;
    }
    let read = |name: &str| -> Value {
        serde_json::from_slice(&std::fs::read(format!("{dir}/{name}")).unwrap()).unwrap()
    };
    let ops_json = std::fs::read(format!("{dir}/ops.json")).unwrap();
    let ops: Vec<Op> = gojson::unmarshal(&ops_json).unwrap();
    let go_answers = read("go-answers.json");
    let go_final = strings(&read("go-final.json"));
    let go_reopened = strings(&read("go-reopened.json"));

    let path = format!("{dir}/rust.db");
    for ext in ["", "-wal", "-shm"] {
        let _ = std::fs::remove_file(format!("{path}{ext}"));
    }
    let s = Store::open(&path).unwrap();
    let mut pending = Vec::new();
    let (mut differ, mut shown) = (0, 0);
    for (i, (op, go)) in ops.iter().zip(go_answers.as_array().unwrap()).enumerate() {
        let mut a = apply(&s, op, &mut pending);
        if i % 100 == 99 {
            a.extend(view(&s));
        }
        if diff(&format!("op {i} {}", op.op), &strings(go), &a, &mut shown) {
            differ += 1;
        }
    }
    println!("{} operations compared, {differ} differ", ops.len());
    let final_rust = view(&s);
    let final_differs = diff("final state", &go_final, &final_rust, &mut shown);
    println!(
        "final state of {} answers: {}",
        go_final.len(),
        if final_differs {
            "differs"
        } else {
            "identical"
        }
    );

    // The Go's database, read by the Rust: what the Go found in it.
    let go_db = Store::open(&format!("{dir}/go.db")).unwrap();
    let read_go = diff(
        "the Rust reading the Go's database",
        &go_reopened,
        &view(&go_db),
        &mut shown,
    );
    println!(
        "the Rust reading the Go's database: {}",
        if read_go {
            "differs"
        } else {
            "identical to the Go's own reading"
        }
    );
    drop(go_db);

    // The Rust's database, read and written by the Go while the Rust store holds it open.
    let module = format!("{}/../compare", env!("CARGO_MANIFEST_DIR"));
    let out = std::process::Command::new("go")
        .args(["test", "-count=1", "-run", "^TestCompareRead$", "."])
        .current_dir(&module)
        .env("CMP_DIR", &dir)
        .env("CMP_READ", &path)
        .env("GOFLAGS", "-p=2")
        .output()
        .expect("running go test");
    assert!(
        out.status.success(),
        "the Go reader failed:\n{}",
        String::from_utf8_lossy(&out.stdout)
    );
    let go_reads = strings(&read("go-reads-rust.db.json"));
    // A second Rust store on the same file, as the Go's was, while the first stays open.
    let fresh = Store::open(&path).unwrap();
    let mut rust_reads = view(&fresh);
    drop(fresh);
    // The Go read before its own write; the fresh store reads after it.
    if let Some(last) = rust_reads.last_mut() {
        *last = last
            .split(',')
            .filter(|x| !x.starts_with("c-go="))
            .collect::<Vec<_>>()
            .join(",");
    }
    let read_rust = diff(
        "the Go reading the Rust's database",
        &rust_reads,
        &go_reads,
        &mut shown,
    );
    println!(
        "the Go reading the Rust's open database: {}",
        if read_rust {
            "differs"
        } else {
            "identical to the Rust's own reading"
        }
    );
    // The Go's write, made while the Rust store was open, is there for the next open.
    s.note(Note {
        updated: BASE,
        state: "open".into(),
        ..notes(0)
    })
    .unwrap();
    drop(s);
    let again = Store::open(&path).unwrap();
    let saw = again
        .states()
        .get("c-go")
        .map(|b| b.as_slice() == br#"{"from":"go"}"#)
        .unwrap_or(false);
    println!(
        "the Go's write to the Rust's open database: {}",
        if saw { "read back" } else { "missing" }
    );
    assert!(differ == 0 && !final_differs && !read_go && !read_rust && saw);
}

gojson::go_struct! {
    struct ImportCase as "compare.ImportCase" {
        pub seeds: Vec<Op> = "seeds" as "[]compare.Op",
    }
}

fn exists(p: &str) -> bool {
    std::path::Path::new(p).exists()
}

/// The import of the old pr-strip and tmux-strip folders side by side with the Go's
/// (compare/import_test.go's TestCompareImport, run first with CMP_IMPORT set): each case's
/// other copy imported into a Rust store the same operations ran on first, and the store's
/// view, the error and the folders left compared with the Go's.
#[test]
fn compare_import() {
    let Ok(dir) = std::env::var("CMP_DIR") else {
        return;
    };
    if dir.is_empty() || std::env::var("CMP_IMPORT").is_err() {
        return;
    }
    let cases: Vec<ImportCase> =
        gojson::unmarshal(&std::fs::read(format!("{dir}/import-cases.json")).unwrap()).unwrap();
    let go: Value =
        serde_json::from_slice(&std::fs::read(format!("{dir}/go-import.json")).unwrap()).unwrap();
    let (mut differ, mut shown) = (0, 0);
    for (i, (c, go)) in cases.iter().zip(go.as_array().unwrap()).enumerate() {
        let case_dir = format!("{dir}/import/{i}");
        let base = format!("{case_dir}/rust");
        let path = format!("{case_dir}/rust.db");
        let _ = std::fs::remove_file(&path);
        let s = Store::open(&path).unwrap();
        let mut pending = Vec::new();
        for op in &c.seeds {
            apply(&s, op, &mut pending);
        }
        let err = s.import(&base);
        // The error names the file, in this copy's folder rather than the Go's.
        let go_base = format!("{case_dir}/go").replace('/', "\\");
        let mut a = vec![err_text(&err).replace(&base.replace('/', "\\"), &go_base)];
        a.extend(view(&s));
        a.push(format!(
            "{} {}",
            exists(&format!("{base}/pr-strip")),
            exists(&format!("{base}/tmux-strip"))
        ));
        if diff(&format!("import case {i}"), &strings(go), &a, &mut shown) {
            differ += 1;
        }
    }
    println!("{} import cases compared, {differ} differ", cases.len());
    assert_eq!(differ, 0);
}
