// wait_test.go, as the Rust carried it over (tests/wait_test.rs).
#include "serving.h"

// A delivery done: repo's release tag, linked to url when it isn't "".
static struct sproto_delivery release(const char *repo, const char *tag, const char *url) {
    char json[512];
    (void)snprintf(json, sizeof json,
                   "{\"done\":true,\"targets\":[{\"repo\":\"%s\",\"tag\":\"%s\",\"releaseURL\":\"%s\","
                   "\"released\":true,\"followed\":true,\"done\":true,\"since\":0}]}",
                   repo, tag, url);
    return delivery_json(json);
}

static struct sproto_note merged(const struct sproto_note *n) {
    return with(n, "", "", "merged");
}

static void wait_on(struct sstore_store *s, const struct sproto_note *n, const char *session) {
    struct error err;
    must(sstore_wait(s, n, str_from(session), &err), &err);
}

static bool wait_refused(struct sstore_store *s, const struct sproto_note *n, const char *session) {
    struct error err;
    return sstore_wait(s, n, str_from(session), &err) != status_ok;
}

// AGT-59: a session waiting on another session's PR is held while it lands and is delivered,
// hears a stall once and its delivery once, each as a remote wait of its own, while the owner hears
// what it always heard and a session that didn't opt in hears nothing.
TEST(a_remote_wait_hears_its_own_notice_and_the_owner_hears_its_own) {
    struct opened o = open_store();
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    struct sproto_note n = handed(o.s);
    wait_on(o.s, &n, "two");
    EXPECT(waiting_is(o.s, "two", "remote wait on r #1"));
    EXPECT(waiting_is(o.s, "one", "landing r #1"));
    struct buf got = waiting_on(sv, "two");
    EXPECT(str_starts_with(B(got), STR("**Remote wait · Checks running** · [t](u)\n")));
    buf_drop(&got);
    struct sproto_conversation c = {0};
    sstore_conversation(o.s, STR("c"), STR("two"), alloc_heap(), &c);
    CHECK(c.prs.some && c.prs.value.len == 1);
    struct buf key = fresh();
    struct buf want_key = fresh();
    sproto_note_key(&c.prs.value.items[0], &key);
    sproto_note_key(&n, &want_key);
    EXPECT_STR_EQ(B(key), B(want_key));
    buf_drop(&want_key);
    buf_drop(&key);
    decl_drop(&sproto_conversation_decl, &c);
    EXPECT(took(o.s, "two", ""));
    EXPECT(took(o.s, "three", ""));
    EXPECT(waiting_is(o.s, "three", ""));

    struct sproto_notice notice;
    sproto_notice_new(&notice, alloc_heap(), STR("Merge stopped"), B(n.title), B(n.url));
    sproto_notice_text(&notice, STR("commit"), STR("abc"));
    struct buf problem = fresh();
    sproto_notice_write(&notice, &problem);
    sproto_notice_drop(&notice);
    bool news = false;
    struct error err;
    must(sstore_trouble(o.s, &n, B(problem), STR("abc"), &news, &err), &err);
    struct buf heard = take(o.s, "one");
    EXPECT_STR_EQ(B(heard), B(problem));
    buf_drop(&heard);
    struct buf stalled = take(o.s, "two");
    EXPECT_CONTAINS(B(stalled), "**Remote wait stalled: t**");
    EXPECT_CONTAINS(B(stalled), "| PR | [t](u) |");
    EXPECT_CONTAINS(B(stalled), "| owner | session `one` |");
    EXPECT_CONTAINS(B(stalled), "| stalled on | Merge stopped |");
    EXPECT_CONTAINS(B(stalled), "| waiting for | its owner's fix |");
    buf_drop(&stalled);
    EXPECT(took(o.s, "two", ""));
    EXPECT(waiting_is(o.s, "two", ""));
    bool cleared = false;
    must(sstore_moot(o.s, &n, STR("def"), &cleared, &err), &err);
    EXPECT(waiting_is(o.s, "two", "remote wait on r #1"));

    struct sproto_note m = merged(&n);
    note_copy(o.s, &m);
    EXPECT(waiting_is(o.s, "two", "remote wait on r #1"));
    (void)deliver(o.s, &m, release("o/r", "v1.0.1", "https://h/o/r/releases/tag/v1.0.1"), "");
    EXPECT(took(o.s, "one", ""));
    struct buf over = take(o.s, "two");
    EXPECT(str_starts_with(B(over), STR("**Remote wait over: t is live**\n")));
    EXPECT(str_find(B(over), STR("Release complete")) == over.len);
    EXPECT_CONTAINS(B(over), "| PR | [t](u) |");
    EXPECT_CONTAINS(B(over), "| owner | session `one` |");
    EXPECT_CONTAINS(B(over), "| release | r [v1.0.1](https://h/o/r/releases/tag/v1.0.1) |");
    buf_drop(&over);
    static const char *const sessions[] = {"one", "two", "three"};
    for (size_t i = 0; i < sizeof sessions / sizeof sessions[0]; i++) {
        EXPECT(took(o.s, sessions[i], ""));
        EXPECT(waiting_is(o.s, sessions[i], ""));
    }
    buf_drop(&problem);
    decl_drop(&sproto_note_decl, &m);
    decl_drop(&sproto_note_decl, &n);
    sstore_server_free(sv);
    opened_drop(&o);
}

// A PR already delivered answers a remote wait at once, and the owner hears nothing again.
TEST(a_remote_wait_on_a_delivered_pr_is_told_at_once) {
    struct opened o = open_store();
    struct sproto_note h = handed(o.s);
    struct sproto_note n = merged(&h);
    note_copy(o.s, &n);
    (void)deliver(o.s, &n, release("o/r", "v2.0.0", ""), "");
    struct buf ignored = take(o.s, "one");
    buf_drop(&ignored);
    wait_on(o.s, &n, "two");
    EXPECT(sstore_remote_over(o.s, &n, STR("two")));
    EXPECT(waiting_is(o.s, "two", ""));
    struct buf got = take(o.s, "two");
    EXPECT(str_starts_with(B(got), STR("**Remote wait over: t is live**")));
    EXPECT_CONTAINS(B(got), "| release | r v2.0.0 |");
    buf_drop(&got);
    EXPECT(took(o.s, "one", ""));
    decl_drop(&sproto_note_decl, &n);
    decl_drop(&sproto_note_decl, &h);
    opened_drop(&o);
}

static struct sproto_note open_pr(int64_t number, const char *title, const char *url) {
    char json[512];
    (void)snprintf(json, sizeof json,
                   "{\"host\":\"h\",\"repo\":\"o/r\",\"number\":%lld,\"title\":\"%s\",\"url\":\"%s\","
                   "\"state\":\"awaiting\",\"detail\":\"\",\"updated\":0,\"pane\":\"%%1\",\"session\":\"one\"}",
                   (long long)number, title, url);
    return note_json(json);
}

// An open PR nobody handed over is waited on through its merge, which is followed from then on with
// no owner, across a restart; the PR's owner can't wait on it, and closed it ends the wait.
TEST(a_remote_wait_on_an_open_pr_is_followed_once_merged) {
    struct opened o = open_store();
    struct sproto_note n = open_pr(3, "t", "u3");
    note_copy(o.s, &n);
    EXPECT(wait_refused(o.s, &n, ""));
    struct sproto_note unknown = note_json("{\"host\":\"h\",\"repo\":\"o/r\",\"number\":4,\"title\":\"\",\"url\":\"\","
                                           "\"state\":\"\",\"detail\":\"\",\"updated\":0,\"pane\":\"\","
                                           "\"session\":\"\"}");
    EXPECT(wait_refused(o.s, &unknown, "two"));
    wait_on(o.s, &n, "two");
    bool following = true;
    struct error err;
    must(sstore_follow_waited(o.s, &n, &following, &err), &err);
    EXPECT(!following && !sstore_landing(o.s, &n));
    reopen(&o);
    EXPECT(waiting_is(o.s, "two", "remote wait on r #3"));
    struct sproto_note m = merged(&n);
    note_copy(o.s, &m);
    must(sstore_follow_waited(o.s, &m, &following, &err), &err);
    EXPECT(following);
    EXPECT(owner_is(o.s, &m, ""));
    EXPECT(waiting_is(o.s, "two", "remote wait on r #3"));

    struct sproto_note closed = open_pr(5, "c", "u5");
    note_copy(o.s, &closed);
    must(sstore_own(o.s, &closed, STR("one"), &err), &err);
    EXPECT(wait_refused(o.s, &closed, "one"));
    wait_on(o.s, &closed, "two");
    struct sproto_note done = with(&closed, "", "", "closed");
    note_copy(o.s, &done);
    struct buf got = take(o.s, "two");
    EXPECT(str_starts_with(B(got), STR("**Remote wait over: c closed without landing**")));
    buf_drop(&got);
    decl_drop(&sproto_note_decl, &done);
    decl_drop(&sproto_note_decl, &closed);
    decl_drop(&sproto_note_decl, &m);
    decl_drop(&sproto_note_decl, &unknown);
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}
