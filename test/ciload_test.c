// ciload_test.go, as the Rust carried it over (tests/ciload_test.rs): strip-protocol's CI load as
// the store keeps it.
#include "support.h"

static struct sproto_ci_job job(int64_t id, const char *status) {
    struct sproto_ci_job j = {.id = id};
    buf_init(&j.status, alloc_heap());
    buf_put(&j.status, str_from(status));
    return j;
}

static struct sproto_queued_pr queued(const char *repo, int64_t number, const char *url, int64_t since) {
    struct sproto_queued_pr q = {.number = number, .since = since};
    buf_init(&q.repo, alloc_heap());
    buf_put(&q.repo, str_from(repo));
    buf_init(&q.url, alloc_heap());
    buf_put(&q.url, str_from(url));
    return q;
}

static void drop_jobs(struct sproto_ci_job *jobs, size_t n) {
    for (size_t i = 0; i < n; i++) {
        decl_drop(&sproto_ci_job_decl, &jobs[i]);
    }
}

TEST(a_job_keeps_when_it_was_first_seen_waiting) {
    struct sproto_ci_load empty = {0};
    struct sproto_ci_job first[] = {job(1, "waiting"), job(2, "running")};
    struct sproto_ci_load held;
    sproto_ci_load_next(&empty, 100, first, 2, nullptr, 0, alloc_heap(), &held);
    CHECK_EQ(held.jobs.len, 2);
    EXPECT_EQ(held.jobs.items[0].seen, 100);
    EXPECT_EQ(held.jobs.items[1].seen, 0);
    struct sproto_ci_job second[] = {job(1, "waiting"), job(3, "waiting")};
    struct sproto_ci_load next;
    sproto_ci_load_next(&held, 400, second, 2, nullptr, 0, alloc_heap(), &next);
    CHECK_EQ(next.jobs.len, 2);
    EXPECT_EQ(next.jobs.items[0].seen, 100);
    EXPECT_EQ(next.jobs.items[1].seen, 400);
    EXPECT_EQ(sproto_ci_load_oldest_wait(&next), 100);
    int64_t running = -1;
    int64_t waiting = -1;
    sproto_ci_load_count(&next, &running, &waiting);
    EXPECT_EQ(running, 0);
    EXPECT_EQ(waiting, 2);
    EXPECT_EQ(next.failed, 0);
    EXPECT_EQ(next.observed, 400);
    drop_jobs(first, 2);
    drop_jobs(second, 2);
    decl_drop(&sproto_ci_load_decl, &held);
    decl_drop(&sproto_ci_load_decl, &next);
}

TEST(the_line_is_in_each_repo_order_of_the_label) {
    struct sproto_ci_load held = {0};
    *DECL_PUSH(held.queue, alloc_heap()) = queued("o/b", 9, "b9", 50);
    struct sproto_queued_pr read[] = {queued("o/b", 7, "b7", 80), queued("o/a", 1, "a1", 90),
                                      queued("o/b", 9, "b9", 0)};
    struct sproto_ci_load next;
    sproto_ci_load_next(&held, 100, nullptr, 0, read, 3, alloc_heap(), &next);
    CHECK_EQ(next.queue.len, 3);
    EXPECT_STR_EQ(B(next.queue.items[0].url), STR("a1"));
    EXPECT_STR_EQ(B(next.queue.items[1].url), STR("b9"));
    EXPECT_STR_EQ(B(next.queue.items[2].url), STR("b7"));
    struct sproto_known known = {0};
    sproto_ci_load_known(&next, alloc_heap(), &known);
    EXPECT_EQ(known.len, 3);
    for (size_t i = 0; i < known.len; i++) {
        if (str_eq(B(known.items[i].url), STR("b9"))) EXPECT_EQ(known.items[i].since, 50);
    }
    sproto_known_drop(&known);
    for (size_t i = 0; i < 3; i++) {
        decl_drop(&sproto_queued_pr_decl, &read[i]);
    }
    decl_drop(&sproto_ci_load_decl, &held);
    decl_drop(&sproto_ci_load_decl, &next);
}

TEST(the_ci_load_outlives_a_restart) {
    struct opened o = open_store();
    struct sproto_ci_load l;
    EXPECT(!sstore_ci_load(o.s, alloc_heap(), &l)); // a new store has a CI load
    struct sproto_ci_load set = {.observed = 5};
    struct sproto_ci_job *j = DECL_PUSH(set.jobs, alloc_heap());
    *j = job(1, "waiting");
    j->seen = 3;
    struct error err;
    must(sstore_set_ci_load(o.s, &set, &err), &err);
    decl_drop(&sproto_ci_load_decl, &set);
    close_store(o.s);
    must(sstore_open(B(o.path), &o.s, &err), &err);
    CHECK(sstore_ci_load(o.s, alloc_heap(), &l)); // after a restart
    EXPECT_EQ(l.observed, 5);
    EXPECT_EQ(sproto_ci_load_oldest_wait(&l), 3);
    decl_drop(&sproto_ci_load_decl, &l);
    opened_drop(&o);
}

static struct sproto_ci_job page_job(int64_t id, const char *repo) {
    struct sproto_ci_job j = job(id, "");
    buf_init(&j.repo, alloc_heap());
    buf_put(&j.repo, str_from(repo));
    buf_init(&j.url, alloc_heap());
    buf_format(&j.url, "https://f/%s/actions/runs/5/jobs/0/attempt/1", repo);
    return j;
}

TEST(a_jobs_run_is_read_from_its_page) {
    const struct {
        const char *page;
        int64_t want;
    } cases[] = {
        {"https://forgejo.romaine.life/romaine-life/pipeline-templates/actions/runs/932/jobs/0/attempt/1", 932},
        {"https://f/o/r/actions/runs/7", 7},
        {"https://f/o/r/actions/runs/x/jobs/0", 0},
        {"", 0},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct sproto_ci_job j = job(0, "");
        buf_init(&j.url, alloc_heap());
        buf_put(&j.url, str_from(cases[i].page));
        EXPECT_EQ(sproto_ci_job_run(&j), cases[i].want);
        decl_drop(&sproto_ci_job_decl, &j);
    }
    struct sproto_ci_load l = {0};
    *DECL_PUSH(l.jobs, alloc_heap()) = page_job(1, "o/a");
    *DECL_PUSH(l.jobs, alloc_heap()) = page_job(2, "o/b");
    struct sproto_ci_load without;
    sproto_ci_load_without_run(&l, STR("o/a"), 5, alloc_heap(), &without);
    CHECK_EQ(without.jobs.len, 1); // without_run took the other repo's run 5 too
    EXPECT_EQ(without.jobs.items[0].id, 2);
    decl_drop(&sproto_ci_load_decl, &l);
    decl_drop(&sproto_ci_load_decl, &without);
}
