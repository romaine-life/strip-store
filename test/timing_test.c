// timing_test.go, as the Rust carried it over (tests/timing_test.rs).
#include "support.h"

// The PRs of session s as conversation c shows them.
static struct sproto_conversation prs(struct sstore_store *s) {
    struct sproto_conversation c;
    sstore_conversation(s, STR("c"), STR("s"), alloc_heap(), &c);
    return c;
}

static size_t count(const struct sproto_conversation *c) {
    return c->prs.some ? c->prs.value.len : 0;
}

TEST(checks_survive_a_restart_and_a_tool_that_did_not_read_them) {
    struct opened o = open_store();
    note(o.s, note_json("{\"repo\":\"o/r\",\"number\":1,\"url\":\"u\",\"state\":\"CI running\",\"updated\":5,"
                        "\"session\":\"s\",\"head\":\"abc\",\"opened\":3,"
                        "\"checks\":[{\"name\":\"CI / build\",\"state\":\"" SPROTO_CHECK_RUNNING "\",\"started\":4}]}"));
    note(o.s, note_json("{\"repo\":\"o/r\",\"number\":1,\"url\":\"u\",\"state\":\"conflict\",\"updated\":6,"
                        "\"session\":\"s\"}"));
    close_store(o.s);
    struct error err;
    must(sstore_open(B(o.path), &o.s, &err), &err);
    struct sproto_conversation c = prs(o.s);
    CHECK_EQ(count(&c), 1);
    const struct sproto_note *got = &c.prs.value.items[0];
    EXPECT_STR_EQ(B(got->head), STR("abc")); // lost the read
    EXPECT_EQ(got->opened, 3);
    CHECK_EQ(got->checks.len, 1);
    EXPECT_EQ(got->checks.items[0].started, 4);
    decl_drop(&sproto_conversation_decl, &c);
    opened_drop(&o);
}

TEST(a_check_moving_is_a_change) {
    struct opened o = open_store();
    note(o.s, note_json("{\"repo\":\"o/r\",\"number\":1,\"url\":\"u\",\"state\":\"CI running\",\"updated\":5,"
                        "\"head\":\"abc\",\"checks\":[{\"name\":\"CI / build\",\"state\":\"" SPROTO_CHECK_RUNNING
                        "\"}]}"));
    EXPECT(note(o.s, note_json("{\"repo\":\"o/r\",\"number\":1,\"url\":\"u\",\"state\":\"CI running\",\"updated\":5,"
                               "\"head\":\"abc\",\"checks\":[{\"name\":\"CI / build\",\"state\":\"" SPROTO_CHECK_PASSED
                               "\",\"took\":9}]}"))); // not a change
    opened_drop(&o);
}

TEST(usual_is_the_median_of_what_ran) {
    struct opened o = open_store();
    const int64_t took[] = {10, 500, 30};
    for (int i = 0; i < 3; i++) {
        char json[1024];
        (void)snprintf(json, sizeof json,
                       "{\"repo\":\"o/r\",\"number\":%d,\"url\":\"u%d\",\"state\":\"merged\",\"updated\":50,"
                       "\"session\":\"s\",\"head\":\"h%d\",\"opened\":100,\"merged\":%lld,"
                       "\"checks\":[{\"name\":\"CI / build\",\"state\":\"" SPROTO_CHECK_PASSED "\",\"took\":%lld},"
                       "{\"name\":\"CI / pcs\",\"state\":\"" SPROTO_CHECK_SKIPPED "\"}]}",
                       i + 1, i, i, (long long)(100 + took[i]), (long long)took[i]);
        for (int k = 0; k < 2; k++) {
            note(o.s, note_json(json)); // read twice, counted once
        }
    }
    // None of these say how long anything takes.
    const char *nothing[] = {
        "\"head\":\"failed\",\"checks\":[{\"name\":\"CI / build\",\"state\":\"" SPROTO_CHECK_FAILED
        "\",\"took\":9000}]",
        "\"head\":\"unfinished\",\"opened\":1,\"merged\":9000,\"state\":\"merged\","
        "\"checks\":[{\"name\":\"CI / build\",\"state\":\"" SPROTO_CHECK_RUNNING "\"}]",
        "\"head\":\"no checks\",\"opened\":1,\"merged\":9000,\"state\":\"merged\"",
    };
    for (int i = 0; i < 3; i++) {
        char json[1024];
        (void)snprintf(json, sizeof json,
                       "{%s,\"repo\":\"o/r\",\"number\":%d,\"url\":\"x%d\",\"updated\":60,\"session\":\"s\"}",
                       nothing[i], 10 + i, i);
        note(o.s, note_json(json));
    }
    struct sproto_conversation c = prs(o.s);
    CHECK_EQ(count(&c), 6);
    for (size_t i = 0; i < c.prs.value.len; i++) {
        const struct sproto_note *p = &c.prs.value.items[i];
        EXPECT_EQ(p->usual, 30); // whole PR usually
        for (size_t k = 0; k < p->checks.len; k++) {
            int64_t want = str_eq(B(p->checks.items[k].name), STR("CI / pcs")) ? 0 : 30;
            EXPECT_EQ(p->checks.items[k].usual, want);
        }
    }
    decl_drop(&sproto_conversation_decl, &c);
    opened_drop(&o);
}

TEST(usual_keeps_to_recent_runs) {
    struct opened o = open_store();
    struct sproto_timings times = {0};
    for (int64_t i = 0; i < (int64_t)SSTORE_TIMINGS_KEPT + 1; i++) {
        struct sproto_timing *t = DECL_PUSH(times, alloc_heap());
        buf_init(&t->repo, alloc_heap());
        buf_init(&t->name, alloc_heap());
        buf_init(&t->source, alloc_heap());
        buf_put(&t->repo, STR("o/r"));
        buf_put(&t->name, STR(SPROTO_WHOLE_PR));
        if (i < (int64_t)SSTORE_TIMINGS_KEPT) {
            buf_format(&t->source, "new%lld", (long long)i);
            t->seconds = 7;
            t->at = 1000 + i;
        } else {
            buf_put(&t->source, STR("old"));
            t->seconds = 900;
            t->at = 1;
        }
    }
    struct error err;
    must(sstore_add_timings(o.s, times.items, times.len, &err), &err);
    EXPECT(sstore_timed(o.s, STR("o/r")));
    EXPECT(!sstore_timed(o.s, STR("o/other")));
    EXPECT_EQ(sstore_usual(o.s, STR("o/r"), STR(SPROTO_WHOLE_PR)), 7);
    sproto_timings_drop(&times);
    opened_drop(&o);
}

TEST(a_database_from_before_checks_opens) {
    struct temp t = temp_new();
    struct buf path = JOIN(&t, "state.db");
    buf_put_byte(&path, '\0');
    sqlite3 *db = nullptr;
    CHECK_EQ(sqlite3_open(path.ptr, &db), SQLITE_OK);
    path.len--;
    CHECK_EQ(sqlite3_exec(db,
                          "CREATE TABLE prs (\n"
                          "\tkey TEXT PRIMARY KEY, host TEXT NOT NULL, repo TEXT NOT NULL, number INTEGER NOT NULL,\n"
                          "\ttitle TEXT NOT NULL, url TEXT NOT NULL, state TEXT NOT NULL, detail TEXT NOT NULL,\n"
                          "\tupdated INTEGER NOT NULL, stale INTEGER NOT NULL);\n"
                          "CREATE TABLE links (\n"
                          "\tkey TEXT NOT NULL, session TEXT NOT NULL, pane TEXT NOT NULL, PRIMARY KEY (key, "
                          "session));\n"
                          "INSERT INTO prs (key, host, repo, number, title, url, state, detail, updated, stale) VALUES "
                          "('/o/r#1', '', 'o/r', 1, 'T', 'u', 'merged', '', 1, 0);\n"
                          "INSERT INTO links (key, session, pane) VALUES ('/o/r#1', 's', '%1');",
                          nullptr, nullptr, nullptr),
             SQLITE_OK);
    CHECK_EQ(sqlite3_close(db), SQLITE_OK);
    struct sstore_store *s = nullptr;
    struct error err;
    must(sstore_open(B(path), &s, &err), &err);
    struct sproto_conversation c = prs(s);
    CHECK_EQ(count(&c), 1);
    EXPECT_EQ(c.prs.value.items[0].head.len, 0);
    EXPECT_STR_EQ(B(c.prs.value.items[0].state), STR("merged"));
    decl_drop(&sproto_conversation_decl, &c);
    close_store(s);
    buf_drop(&path);
    temp_drop(&t);
}

TEST(a_release_is_followed_until_its_run_ends) {
    struct opened o = open_store();
    const char *json = "{\"repo\":\"o/r\",\"number\":7,\"url\":\"u7\",\"state\":\"merged\",\"updated\":50,"
                       "\"session\":\"s\",\"head\":\"h7\",\"merge\":\"m7\",\"opened\":100,\"ciStarted\":110,"
                       "\"ciFinished\":400,\"merged\":500,\"release\":\"" SPROTO_CHECK_RUNNING "\","
                       "\"releaseStarted\":510,"
                       "\"checks\":[{\"name\":\"CI / build\",\"state\":\"" SPROTO_CHECK_PASSED "\",\"took\":290}]}";
    note(o.s, note_json(json));
    struct sstore_open_prs open;
    sstore_unfinished(o.s, alloc_heap(), &open);
    CHECK_EQ(open.len, 1); // a releasing PR isn't followed
    EXPECT_STR_EQ(B(open.items[0].note.merge), STR("m7"));
    sstore_open_prs_drop(&open);
    struct sproto_note n = note_json(json);
    set(&n.release, SPROTO_CHECK_PASSED);
    n.released = 690;
    EXPECT(note(o.s, n)); // not a change
    sstore_unfinished(o.s, alloc_heap(), &open);
    EXPECT_EQ(open.len, 0); // a released PR is still followed
    sstore_open_prs_drop(&open);
    struct sproto_conversation c = prs(o.s);
    CHECK_EQ(count(&c), 1);
    const struct sproto_note *got = &c.prs.value.items[0];
    EXPECT_EQ(got->usual_ci, 290);
    EXPECT_EQ(got->usual_release, 180);
    EXPECT_EQ(got->usual_total, 580);
    EXPECT_EQ(got->released, 690);
    decl_drop(&sproto_conversation_decl, &c);
    // A tool that didn't read the PR leaves its stages alone.
    note(o.s, note_json("{\"repo\":\"o/r\",\"number\":7,\"url\":\"u7\",\"state\":\"merged\",\"updated\":60,"
                        "\"session\":\"s\"}"));
    c = prs(o.s);
    CHECK_EQ(count(&c), 1);
    got = &c.prs.value.items[0];
    EXPECT_STR_EQ(B(got->release), STR(SPROTO_CHECK_PASSED)); // lost the stages
    EXPECT_EQ(got->ci_started, 110);
    decl_drop(&sproto_conversation_decl, &c);
    opened_drop(&o);
}
