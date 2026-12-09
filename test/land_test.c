// land_test.go, as the Rust carried it over (tests/land_test.rs).
#include "serving.h"

static bool trouble(struct sstore_store *s, const struct sproto_note *n, const char *problem, const char *head) {
    bool news = false;
    struct error err;
    must(sstore_trouble(s, n, str_from(problem), str_from(head), &news, &err), &err);
    return news;
}

static bool moot(struct sstore_store *s, const struct sproto_note *n, const char *head) {
    bool cleared = false;
    struct error err;
    must(sstore_moot(s, n, str_from(head), &cleared, &err), &err);
    return cleared;
}

static void give(struct sstore_store *s, const struct sproto_note *n, const char *from, const char *to) {
    struct error err;
    must(sstore_give(s, n, str_from(from), str_from(to), &err), &err);
}

// give's failure, which must name want.
static bool give_fails(struct sstore_store *s, const struct sproto_note *n, const char *from, const char *to,
                       const char *want) {
    struct error err;
    if (sstore_give(s, n, str_from(from), str_from(to), &err) == status_ok) return false;
    return str_find(error_text(&err), str_from(want)) < error_text(&err).len;
}

static void own(struct sstore_store *s, const struct sproto_note *n, const char *session) {
    struct error err;
    must(sstore_own(s, n, str_from(session), &err), &err);
}

TEST(a_problem_is_told_once_and_a_new_one_is_told) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    EXPECT(took(o.s, "one", ""));
    EXPECT(trouble(o.s, &n, "failed on abc", "abc"));
    EXPECT(took(o.s, "one", "failed on abc"));
    EXPECT(took(o.s, "one", ""));
    EXPECT(!trouble(o.s, &n, "failed on abc", "abc"));
    EXPECT(trouble(o.s, &n, "failed on def", "def"));
    EXPECT(took(o.s, "one", "failed on def"));
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

// The PRs of session's conversation c.
static struct sproto_conversation conversation(struct sstore_store *s, const char *session) {
    struct sproto_conversation c;
    sstore_conversation(s, STR("c"), str_from(session), alloc_heap(), &c);
    return c;
}

// A clean landing wakes nobody (AGT-83).
TEST(another_session_hears_nothing_and_a_delivered_pr_wakes_nobody) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    (void)trouble(o.s, &n, "failed", "abc");
    EXPECT(took(o.s, "two", ""));
    struct sproto_note merged = with(&n, "", "", "merged");
    note_copy(o.s, &merged);
    EXPECT(took(o.s, "one", ""));
    EXPECT(!sstore_landing(o.s, &merged));
    struct sproto_conversation c = conversation(o.s, "one");
    CHECK(c.prs.some && c.prs.value.len == 1);
    EXPECT(!c.prs.value.items[0].delivered);
    decl_drop(&sproto_conversation_decl, &c);
    EXPECT(deliver(o.s, &merged, delivered(B(merged.repo)), ""));
    EXPECT(took(o.s, "one", ""));
    c = conversation(o.s, "one");
    CHECK(c.prs.some && c.prs.value.len == 1);
    EXPECT(c.prs.value.items[0].delivered);
    decl_drop(&sproto_conversation_decl, &c);
    decl_drop(&sproto_note_decl, &merged);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

TEST(landing_survives_a_restart_and_a_read_of_the_pr) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    (void)trouble(o.s, &n, "failed", "abc");
    EXPECT(took(o.s, "one", "failed"));
    struct sproto_note read = with(&n, "", "", nullptr);
    set(&read.detail, "1 check(s) failed");
    note_copy(o.s, &read);
    EXPECT(sstore_landing(o.s, &read));
    reopen(&o);
    EXPECT(sstore_landing(o.s, &read));
    EXPECT(took(o.s, "one", ""));
    decl_drop(&sproto_note_decl, &read);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

TEST(a_problems_head_is_kept_and_a_push_past_it_makes_it_moot) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    (void)trouble(o.s, &n, "failed on abc", "abc");
    reopen(&o);
    struct sstore_problems p;
    sstore_problems(o.s, STR("one"), alloc_heap(), &p);
    CHECK_EQ(p.len, 1);
    EXPECT_STR_EQ(B(p.items[0].head), STR("abc"));
    sstore_problems_drop(&p);
    sstore_problems(o.s, STR("two"), alloc_heap(), &p);
    EXPECT_EQ(p.len, 0);
    sstore_problems_drop(&p);
    EXPECT(!moot(o.s, &n, "abc"));
    EXPECT(moot(o.s, &n, "def"));
    EXPECT(took(o.s, "one", ""));
    EXPECT(sstore_front(o.s, &n));
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

TEST(an_older_database_gains_the_problems_head) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    exec(o.s, "ALTER TABLE landing DROP COLUMN problem_head");
    exec(o.s, "UPDATE landing SET problem = 'failed'");
    reopen(&o);
    struct sstore_problems p;
    sstore_problems(o.s, STR("one"), alloc_heap(), &p);
    EXPECT_EQ(p.len, 0);
    sstore_problems_drop(&p);
    EXPECT(!moot(o.s, &n, "def"));
    EXPECT(!sstore_front(o.s, &n));
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

// AGENT-241, AGT-37: hearing a PR's problem or delivery is its owner's alone.
TEST(only_the_owner_hears_a_prs_problem_and_nobody_its_delivery) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    struct sproto_note read = with(&n, "two", "%2", nullptr);
    note_copy(o.s, &read);
    hand(o.s, &read);
    EXPECT(owner_is(o.s, &n, "one"));
    (void)trouble(o.s, &n, "failed", "abc");
    EXPECT(took(o.s, "two", ""));
    struct sstore_problems p;
    sstore_problems(o.s, STR("two"), alloc_heap(), &p);
    EXPECT_EQ(p.len, 0);
    sstore_problems_drop(&p);
    EXPECT(took(o.s, "one", "failed"));
    struct sproto_note merged = with(&n, "", "", "merged");
    note_copy(o.s, &merged);
    EXPECT(waiting_is(o.s, "two", ""));
    (void)deliver(o.s, &merged, delivered(B(n.repo)), "");
    struct sproto_note late = with(&read, "three", "%3", "merged");
    note_copy(o.s, &late);
    reopen(&o);
    struct buf alert = fresh();
    sstore_alert_for(o.s, &n, &alert);
    EXPECT(is(alert, "one"));
    const char *sessions[] = {"one", "two", "three"};
    for (size_t i = 0; i < 3; i++) {
        EXPECT(took(o.s, sessions[i], ""));
    }
    decl_drop(&sproto_note_decl, &late);
    decl_drop(&sproto_note_decl, &merged);
    decl_drop(&sproto_note_decl, &read);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

// AGT-37: the owner gives a PR to another session, or frees it.
TEST(the_owner_gives_a_pr_away_or_frees_it) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    (void)trouble(o.s, &n, "failed", "abc");
    EXPECT(give_fails(o.s, &n, "two", "three", "session one owns"));
    give(o.s, &n, "one", "two");
    EXPECT(took(o.s, "one", ""));
    EXPECT(took(o.s, "two", "failed"));
    struct sproto_conversation c = conversation(o.s, "two");
    EXPECT(c.prs.some && c.prs.value.len == 1);
    decl_drop(&sproto_conversation_decl, &c);
    give(o.s, &n, "two", "");
    reopen(&o);
    EXPECT(owner_is(o.s, &n, ""));
    EXPECT(give_fails(o.s, &n, "two", "three", "nobody owns"));
    struct sproto_note next = with(&n, "four", "%4", nullptr);
    note_copy(o.s, &next);
    hand(o.s, &next);
    EXPECT(owner_is(o.s, &n, "four"));
    decl_drop(&sproto_note_decl, &next);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

// AGT-37: the session that opened a PR and left it open owns it, whoever hands it over.
TEST(the_session_that_opened_a_pr_owns_it) {
    struct opened o = open_store();
    struct sproto_note n = note_json("{\"host\":\"h\",\"repo\":\"o/r\",\"number\":1,\"title\":\"t\",\"url\":\"u\","
                                     "\"state\":\"awaiting\",\"detail\":\"\",\"updated\":0,\"session\":\"opener\","
                                     "\"pane\":\"%1\"}");
    note_copy(o.s, &n);
    own(o.s, &n, "opener");
    struct sproto_note other = with(&n, "other", "%2", nullptr);
    note_copy(o.s, &other);
    hand(o.s, &other);
    own(o.s, &other, "other");
    EXPECT(owner_is(o.s, &n, "opener"));
    EXPECT(waiting_is(o.s, "opener", "landing r #1"));
    decl_drop(&sproto_note_decl, &other);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

// AGT-37: a database from before owners gives each PR handed over the session its history says
// handed it over, or its one linked session.
TEST(an_older_database_gives_each_pr_its_handing_session) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    struct sproto_note over = with(&n, nullptr, nullptr, nullptr);
    set(&over.detail, "handed over");
    note_copy(o.s, &over);
    struct sproto_note read = with(&n, "two", "%2", nullptr);
    note_copy(o.s, &read);
    struct sproto_note only = with(&n, "solo", "%3", nullptr);
    only.number = 2;
    set(&only.url, "u2");
    note_copy(o.s, &only);
    hand(o.s, &only);
    exec(o.s, "DROP TABLE land_owner");
    reopen(&o);
    EXPECT(owner_is(o.s, &n, "one"));
    EXPECT(owner_is(o.s, &only, "solo"));
    decl_drop(&sproto_note_decl, &only);
    decl_drop(&sproto_note_decl, &read);
    decl_drop(&sproto_note_decl, &over);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

TEST(an_older_databases_told_flag_counts_for_every_linked_session) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    struct sproto_note read = with(&n, "two", "%2", nullptr);
    note_copy(o.s, &read);
    exec(o.s, "DROP TABLE land_told");
    exec(o.s, "ALTER TABLE landing ADD COLUMN told INTEGER NOT NULL DEFAULT 0");
    exec(o.s, "UPDATE landing SET problem = 'failed', problem_head = 'abc', told = 1");
    reopen(&o);
    EXPECT(took(o.s, "one", ""));
    EXPECT(took(o.s, "two", ""));
    EXPECT_EQ(count(o.s, "SELECT COUNT(*) FROM pragma_table_info('landing') WHERE name = 'told'"), 0);
    decl_drop(&sproto_note_decl, &read);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

// A session landing several PRs at once waits on the first it handed over.
TEST(a_session_landing_several_prs_names_the_first_handed_over) {
    struct opened o = open_store();
    struct sproto_note notes[3];
    const char *repos[] = {"o/a", "o/b", "o/c"};
    for (int i = 0; i < 3; i++) {
        char json[256];
        (void)snprintf(json, sizeof json,
                       "{\"host\":\"h\",\"repo\":\"%s\",\"number\":%d,\"title\":\"t\",\"url\":\"u\","
                       "\"state\":\"CI running\",\"detail\":\"\",\"updated\":0,\"session\":\"one\",\"pane\":\"%%1\"}",
                       repos[i], i + 1);
        notes[i] = note_json(json);
        note_copy(o.s, &notes[i]);
        hand(o.s, &notes[i]);
    }
    for (int i = 0; i < 50; i++) {
        CHECK(waiting_is(o.s, "one", "landing a #1"));
    }
    struct sproto_note first = with(&notes[0], "", "", "closed");
    note_copy(o.s, &first);
    for (int i = 0; i < 50; i++) {
        CHECK(waiting_is(o.s, "one", "landing b #2"));
    }
    decl_drop(&sproto_note_decl, &first);
    for (int i = 0; i < 3; i++) {
        decl_drop(&sproto_note_decl, &notes[i]);
    }
    opened_drop(&o);
}

// The key of the PR the server says was handed over.
static void handed_key(void *context, const struct sproto_note *n) {
    sproto_note_key(n, context);
}

TEST(a_hand_over_is_read_at_once) {
    struct opened o = open_store();
    struct sproto_note n = note_json("{\"host\":\"h\",\"repo\":\"o/r\",\"number\":1,\"title\":\"t\",\"url\":\"u\","
                                     "\"state\":\"merged\",\"detail\":\"\",\"updated\":0,\"pane\":\"\","
                                     "\"session\":\"\"}");
    note_copy(o.s, &n);
    struct buf read = fresh();
    struct sstore_hooks hooks = {.context = &read, .handed = handed_key};
    struct sstore_server *sv;
    sstore_server_new(o.s, &hooks, &sv);
    struct buf said = answer(sv, "land",
                             STR("{\"host\":\"h\",\"repo\":\"o/r\",\"number\":1,\"title\":\"\",\"url\":\"\","
                                 "\"state\":\"\",\"detail\":\"\",\"updated\":0,\"pane\":\"\",\"session\":\"\"}"));
    EXPECT(is(said, "false"));
    struct buf key = fresh();
    sproto_note_key(&n, &key);
    EXPECT_STR_EQ(B(read), B(key));
    EXPECT(sstore_is_delivering(o.s, &n));
    buf_drop(&key);
    buf_drop(&read);
    sstore_server_free(sv);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}
