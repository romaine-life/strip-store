// approval_test.go, as the Rust carried it over (tests/approval_test.rs). The held block the
// server makes of a request (its waiting_on) comes with the server; here the request's post is
// read where the server takes it, sstore_approval_posts.
#include "landing.h"

static struct sproto_clock now(void) {
    return (struct sproto_clock){.now = platform_unix_ns() / 1000000000};
}

static struct sstore_approval approval(const char *kind, const char *scope, const char *id, const char *url,
                                       int64_t expires, const char *reason, int64_t minutes) {
    struct sstore_approval a;
    sstore_copy(&sstore_approval_decl, &(struct sstore_approval){0}, &a, alloc_heap());
    set(&a.kind, kind);
    set(&a.scope, scope);
    set(&a.id, id);
    set(&a.approve_url, url);
    a.request_expires_at = expires;
    set(&a.reason, reason);
    a.minutes = minutes;
    return a;
}

static struct sstore_decision decision(const char *status, const char *by, int64_t until) {
    struct sstore_decision d;
    sstore_copy(&sstore_decision_decl, &(struct sstore_decision){0}, &d, alloc_heap());
    set(&d.status, status);
    set(&d.decided_by, by);
    d.grant_expires_at = until;
    return d;
}

static void add(struct sstore_store *s, const char *session, const struct sstore_approval *a, int64_t filed) {
    struct error err;
    must(sstore_add_approval(s, str_from(session), a, filed, &err), &err);
}

// Decides a with d (taken), saying whether it was news.
static bool decide(struct sstore_store *s, const struct sstore_approval *a, struct sstore_decision d) {
    bool news = false;
    struct error err;
    must(sstore_decide(s, a, &d, &news, &err), &err);
    decl_drop(&sstore_decision_decl, &d);
    return news;
}

// session's held posts, joined.
static struct buf posts_of(struct sstore_store *s, const char *session) {
    struct sstore_names posts;
    struct sstore_names rows;
    sstore_approval_posts(s, str_from(session), now(), alloc_heap(), &posts, &rows);
    struct buf all = fresh();
    for (size_t i = 0; i < posts.len; i++) {
        buf_put(&all, B(posts.items[i]));
    }
    sstore_names_drop(&posts);
    sstore_names_drop(&rows);
    return all;
}

static struct buf clock_at(int64_t at) {
    struct buf b = fresh();
    sproto_clock_at(at, now(), &b);
    return b;
}

// The approval session's window gets, read back.
static struct sstore_approval window(struct sstore_store *s, const char *session, struct buf *json) {
    sstore_window_approval(s, str_from(session), json);
    struct sstore_approval a = {0};
    struct error err;
    must(decl_json_read(&sstore_approval_decl, B(*json), &a, alloc_heap(), &err), &err);
    return a;
}

// AGT-74: a grant a session asked for holds it while pending, through a restart, shows in its
// held block as the request's post with its link, goes to its window as JSON, and once decided
// holds nothing and is heard once, in one line.
TEST(an_approval_holds_its_session_until_decided_and_is_heard_once) {
    struct opened o = open_store();
    int64_t lapses = now().now + (int64_t)30 * 60;
    struct sstore_approval a = approval(SPROTO_APPROVAL_BREAK_GLASS, "", "bg1",
                                        "https://auth.romaine.life/break-glass/bg1", lapses, "restart *argo*", 60);
    add(o.s, "one", &a, 100);
    reopen(&o);

    EXPECT(waiting_is(o.s, "one", "break-glass approval"));
    EXPECT(waiting_is(o.s, "two", ""));
    struct buf post = posts_of(o.s, "one");
    struct buf lapse = clock_at(lapses);
    struct buf lapse_row = fresh();
    buf_format(&lapse_row, "| lapses at | %.*s |", (int)lapse.len, lapse.ptr);
    buf_put_byte(&lapse_row, '\0');
    EXPECT_CONTAINS(B(post), "**Break-glass requested**");
    EXPECT_CONTAINS(B(post), "| reason | restart \\*argo\\* |");
    EXPECT_CONTAINS(B(post), "| request | [Break-glass for 60 minutes](https://auth.romaine.life/break-glass/bg1) |");
    EXPECT_CONTAINS(B(post), lapse_row.ptr);
    EXPECT_CONTAINS(B(post), "| waiting for | Nelson to approve or deny it |");
    buf_drop(&post);
    buf_drop(&lapse);
    buf_drop(&lapse_row);
    struct buf json = fresh();
    struct sstore_approval sent = window(o.s, "one", &json);
    EXPECT(sstore_equal(&sstore_approval_decl, &sent, &a));
    decl_drop(&sstore_approval_decl, &sent);
    buf_drop(&json);
    struct sstore_pending_approvals pending;
    sstore_pending_approvals(o.s, alloc_heap(), &pending);
    CHECK_EQ(pending.len, 1);
    EXPECT_STR_EQ(B(pending.items[0].session), STR("one"));
    EXPECT(sstore_equal(&sstore_approval_decl, &pending.items[0].approval, &a));
    sstore_pending_approvals_drop(&pending);
    EXPECT(took(o.s, "one", ""));

    EXPECT(!decide(o.s, &a, decision("pending", "", 0)));
    int64_t until = now().now + 3600;
    EXPECT(decide(o.s, &a, decision(SSTORE_APPROVAL_APPROVED, "nelson@romaine.life", until)));
    EXPECT(!decide(o.s, &a, decision(SSTORE_APPROVAL_DENIED, "", 0)));
    EXPECT(waiting_is(o.s, "one", ""));
    post = posts_of(o.s, "one");
    EXPECT_EQ(post.len, 0);
    buf_drop(&post);
    json = fresh();
    sstore_window_approval(o.s, STR("one"), &json);
    EXPECT_EQ(json.len, 0);
    buf_drop(&json);
    reopen(&o);
    struct buf at = clock_at(until);
    struct buf want = fresh();
    buf_format(&want,
               "Break-glass approved by nelson@romaine.life until %.*s: owner-guard lets this session past while "
               "it lasts.",
               (int)at.len, at.ptr);
    buf_put_byte(&want, '\0');
    EXPECT(took(o.s, "one", want.ptr));
    EXPECT(took(o.s, "one", ""));
    EXPECT_EQ(o.s->approvals.len, 0);
    buf_drop(&at);
    buf_drop(&want);
    decl_drop(&sstore_approval_decl, &a);
    opened_drop(&o);
}

// What a session hears of each outcome, in one line, with nothing filed again.
TEST(each_outcome_is_one_line) {
    int64_t lapsed = now().now - 60;
    struct buf at = clock_at(lapsed);
    struct buf expired = fresh();
    buf_format(&expired, "Azure access request lapsed undecided at %.*s; strip-owner doesn't file it again.",
               (int)at.len, at.ptr);
    buf_put_byte(&expired, '\0');
    struct {
        const char *kind;
        const char *status;
        const char *by;
        const char *want;
    } cases[] = {
        {SPROTO_APPROVAL_AZURE, SSTORE_APPROVAL_APPROVED, "n",
         "Azure access approved by n: run `romaine-auth azure login` to sign the Azure CLI in."},
        {SPROTO_APPROVAL_BREAK_GLASS, SSTORE_APPROVAL_DENIED, "n", "Break-glass request denied by n."},
        {SPROTO_APPROVAL_AZURE, SSTORE_APPROVAL_EXPIRED, "", expired.ptr},
        {SPROTO_APPROVAL_BREAK_GLASS, SSTORE_APPROVAL_REVOKED, "n", "Break-glass request revoked by n."},
        {SPROTO_APPROVAL_BREAK_GLASS, SSTORE_APPROVAL_GONE, "",
         "Break-glass request bg7 ended: auth no longer has it, and strip-owner doesn't file it again."},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct sstore_approval_rec rec = {
            .a = approval(cases[i].kind, "", "bg7", "", lapsed, "", 0),
            .decision = decision(cases[i].status, cases[i].by, 0),
        };
        struct buf got = fresh();
        sstore_grant_outcome(&rec, now(), &got);
        EXPECT_STR_EQ(B(got), str_from(cases[i].want));
        EXPECT_EQ(str_find(B(got), STR("\n")), got.len);
        buf_drop(&got);
        decl_drop(&sstore_approval_decl, &rec.a);
        decl_drop(&sstore_decision_decl, &rec.decision);
    }
    buf_drop(&at);
    buf_drop(&expired);
}

// A request beside a PR is one row of the held block's table, linked.
TEST(an_approval_beside_a_pr_is_a_table_row) {
    struct opened o = open_store();
    struct sproto_note n = handed(o.s);
    struct sstore_approval a = approval(SPROTO_APPROVAL_AZURE, "", "az1", "https://a/az1", 0, "r", 0);
    add(o.s, "one", &a, 1);
    struct sstore_names posts;
    struct sstore_names rows;
    sstore_approval_posts(o.s, STR("one"), now(), alloc_heap(), &posts, &rows);
    CHECK_EQ(rows.len, 1);
    EXPECT_STR_EQ(B(rows.items[0]), STR("| [Azure access](https://a/az1) | waiting for Nelson's decision |"));
    sstore_names_drop(&posts);
    sstore_names_drop(&rows);
    decl_drop(&sstore_approval_decl, &a);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}

// ATC-293: a scoped grant is auth's break-glass request with a scope. It is kept through a
// restart, goes to the window with its scope, and is shown and heard by its scope first.
TEST(a_scoped_grant_is_shown_by_its_scope) {
    struct opened o = open_store();
    struct sstore_approval a = approval(SPROTO_APPROVAL_BREAK_GLASS, "ssh upstairspc", "bg2",
                                        "https://auth.romaine.life/break-glass/bg2", 0, "read its logs", 60);
    add(o.s, "one", &a, 100);
    reopen(&o);
    struct buf post = posts_of(o.s, "one");
    EXPECT_CONTAINS(B(post), "**ssh upstairspc requested**");
    EXPECT_CONTAINS(B(post),
                    "| request | [ssh upstairspc for 60 minutes](https://auth.romaine.life/break-glass/bg2) |");
    buf_drop(&post);
    struct buf json = fresh();
    struct sstore_approval sent = window(o.s, "one", &json);
    EXPECT(sstore_equal(&sstore_approval_decl, &sent, &a));
    EXPECT_CONTAINS(B(json), "\"kind\":\"break-glass\",\"scope\":\"ssh upstairspc\"");
    decl_drop(&sstore_approval_decl, &sent);
    buf_drop(&json);
    int64_t until = now().now + 3600;
    (void)decide(o.s, &a, decision(SSTORE_APPROVAL_APPROVED, "n", until));
    struct buf at = clock_at(until);
    struct buf want = fresh();
    buf_format(&want,
               "ssh upstairspc approved by n until %.*s: owner-guard lets this session's calls within it past "
               "while it lasts.",
               (int)at.len, at.ptr);
    buf_put_byte(&want, '\0');
    EXPECT(took(o.s, "one", want.ptr));
    struct sstore_approval_rec denied = {.a = a, .decision = decision(SSTORE_APPROVAL_DENIED, "n", 0)};
    struct buf got = fresh();
    sstore_grant_outcome(&denied, now(), &got);
    EXPECT_STR_EQ(B(got), STR("ssh upstairspc request denied by n."));
    buf_drop(&got);
    decl_drop(&sstore_decision_decl, &denied.decision);
    buf_drop(&at);
    buf_drop(&want);
    decl_drop(&sstore_approval_decl, &a);
    opened_drop(&o);
}

// A database from before scopes gains the column as it opens, its requests read with none.
TEST(an_older_database_gains_the_scope) {
    struct opened o = open_store();
    struct sstore_approval old = approval(SPROTO_APPROVAL_BREAK_GLASS, "", "old", "https://a/old", 0, "r", 0);
    add(o.s, "one", &old, 1);
    exec(o.s, "ALTER TABLE approvals DROP COLUMN scope");
    reopen(&o);
    struct sstore_pending_approvals p;
    sstore_pending_approvals(o.s, alloc_heap(), &p);
    CHECK_EQ(p.len, 1);
    EXPECT_STR_EQ(B(p.items[0].approval.id), STR("old"));
    EXPECT_EQ(p.items[0].approval.scope.len, 0);
    sstore_pending_approvals_drop(&p);
    struct sstore_approval new =
        approval(SPROTO_APPROVAL_BREAK_GLASS, "cluster", "new", "https://a/new", 0, "r", 0);
    add(o.s, "two", &new, 2);
    reopen(&o);
    struct sstore_approval got;
    CHECK(sstore_pending_kind(o.s, STR("two"), STR(SPROTO_APPROVAL_BREAK_GLASS), alloc_heap(), &got));
    EXPECT_STR_EQ(B(got.scope), STR("cluster"));
    decl_drop(&sstore_approval_decl, &got);
    decl_drop(&sstore_approval_decl, &new);
    decl_drop(&sstore_approval_decl, &old);
    opened_drop(&o);
}
