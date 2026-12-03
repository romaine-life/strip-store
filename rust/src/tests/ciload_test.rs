//! ciload_test.go, carried over: strip-protocol's CI load as the store keeps it.

use super::*;
use strip_protocol::{CIJob, CILoad, QueuedPR};

fn job(id: i64, status: &str) -> CIJob {
    CIJob {
        id,
        status: status.into(),
        ..CIJob::default()
    }
}

fn queued(repo: &str, number: i64, url: &str, since: i64) -> QueuedPR {
    QueuedPR {
        repo: repo.into(),
        number,
        url: url.into(),
        since,
        ..QueuedPR::default()
    }
}

#[test]
fn a_job_keeps_when_it_was_first_seen_waiting() {
    let held = CILoad::default().next(100, &[job(1, "waiting"), job(2, "running")], &[]);
    assert!(
        held.jobs[0].seen == 100 && held.jobs[1].seen == 0,
        "first reading: {:?}",
        held.jobs
    );
    let next = held.next(400, &[job(1, "waiting"), job(3, "waiting")], &[]);
    assert!(
        next.jobs[0].seen == 100 && next.jobs[1].seen == 400 && next.oldest_wait() == 100,
        "second reading: {:?}",
        next.jobs
    );
    assert_eq!(next.count(), (0, 2));
    assert!(
        next.failed == 0 && next.observed == 400,
        "a read that worked: {next:?}"
    );
}

#[test]
fn the_line_is_in_each_repo_order_of_the_label() {
    let held = CILoad {
        queue: vec![queued("o/b", 9, "b9", 50)],
        ..CILoad::default()
    };
    let next = held.next(
        100,
        &[],
        &[
            queued("o/b", 7, "b7", 80),
            queued("o/a", 1, "a1", 90),
            queued("o/b", 9, "b9", 0),
        ],
    );
    let got: Vec<&str> = next.queue.iter().map(|q| q.url.as_str()).collect();
    assert_eq!(got, ["a1", "b9", "b7"]);
    let known = next.known();
    assert!(known["b9"] == 50 && known.len() == 3, "known = {known:?}");
}

#[test]
fn the_ci_load_outlives_a_restart() {
    let (s, path, _t) = open();
    assert!(s.ci_load().is_none(), "a new store has a CI load");
    s.set_ci_load(CILoad {
        observed: 5,
        jobs: vec![CIJob {
            seen: 3,
            ..job(1, "waiting")
        }],
        ..CILoad::default()
    })
    .unwrap();
    s.close().unwrap();
    let s = Store::open(&path).unwrap();
    let l = s.ci_load().expect("after a restart");
    assert!(l.observed == 5 && l.oldest_wait() == 3, "{l:?}");
}

#[test]
fn a_jobs_run_is_read_from_its_page() {
    for (page, want) in [
        (
            "https://forgejo.romaine.life/romaine-life/pipeline-templates/actions/runs/932/jobs/0/attempt/1",
            932,
        ),
        ("https://f/o/r/actions/runs/7", 7),
        ("https://f/o/r/actions/runs/x/jobs/0", 0),
        ("", 0),
    ] {
        let j = CIJob {
            url: page.into(),
            ..CIJob::default()
        };
        assert_eq!(j.run(), want, "run({page:?})");
    }
    let page_job = |id: i64, repo: &str| CIJob {
        id,
        repo: repo.into(),
        url: format!("https://f/{repo}/actions/runs/5/jobs/0/attempt/1"),
        ..CIJob::default()
    };
    let l = CILoad {
        jobs: vec![page_job(1, "o/a"), page_job(2, "o/b")],
        ..CILoad::default()
    }
    .without_run("o/a", 5);
    assert!(
        l.jobs.len() == 1 && l.jobs[0].id == 2,
        "without_run took the other repo's run 5 too: {:?}",
        l.jobs
    );
}
