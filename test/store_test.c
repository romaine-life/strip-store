// store_test.go, as the Rust carried it over (tests/store_test.rs), with a test of the answer's
// line as it goes out.
#include "serving.h"

static bool save(struct sstore_store *s, const char *id, int64_t version, const char *state) {
    return sstore_save(s, str_from(id), version, str_from(state));
}

static struct sproto_conversation conversation(struct sstore_store *s, const char *id, const char *session) {
    struct sproto_conversation c;
    sstore_conversation(s, str_from(id), str_from(session), alloc_heap(), &c);
    return c;
}

// The conversation's state, decoded from the base64 its JSON holds.
static struct buf state_of(const struct sproto_conversation *c) {
    struct buf out = fresh();
    struct error err;
    if (c->state.some) must(sproto_bytes_decode(B(c->state.value), &out, &err), &err);
    return out;
}

static size_t prs_len(const struct sproto_conversation *c) {
    return c->prs.some ? c->prs.value.len : 0;
}

static size_t history_len(const struct sproto_conversation *c) {
    return c->history.some ? c->history.value.len : 0;
}

// What a session's window keeps, given back to a store that starts empty: nothing of the session's is
// lost, a PR it can't know the state of is to be read, and giving it again says the same.
TEST(a_session_is_given_back_whole) {
    struct opened o = open_store();
    struct error err;
    note(o.s, pr("one", "awaiting", 10));
    struct sproto_note n = pr("one", "awaiting", 10);
    sstore_hand(o.s, &n);
    CHECK(sstore_trouble(o.s, &n, STR("CI failed"), STR("abc")));
    CHECK(sstore_save(o.s, STR("claude-one"), 0, STR("{\"focus\":{\"team\":\"x\"}}")));
    sstore_ask(o.s, STR("one"), STR("look again"));
    struct sstore_approval a = {0};
    set(&a.kind, "azure");
    set(&a.id, "7");
    must(sstore_add_approval(o.s, STR("one"), &a, 5, &err), &err);
    decl_drop(&sstore_approval_decl, &a);
    struct buf kept = fresh();
    sstore_keep(o.s, STR("one"), &kept);
    opened_drop(&o);

    o = open_store();
    must(sstore_take(o.s, STR("one"), B(kept), &err), &err);
    struct buf again = fresh();
    sstore_keep(o.s, STR("one"), &again);
    EXPECT_STR_EQ(B(again), B(kept));
    struct sstore_open_prs open;
    sstore_unfinished(o.s, alloc_heap(), &open);
    CHECK_EQ(open.len, 1);
    EXPECT(open.items[0].stale);
    sstore_open_prs_drop(&open);

    // The window closes: only the PR handed over stays, to its end.
    sstore_end(o.s, STR("one"));
    struct sproto_conversation c = conversation(o.s, "claude-one", "one");
    EXPECT_EQ(c.version, 0);
    EXPECT_EQ(prs_len(&c), 0);
    EXPECT_EQ(history_len(&c), 0);
    decl_drop(&sproto_conversation_decl, &c);
    EXPECT(sstore_landing(o.s, &n));
    decl_drop(&sproto_note_decl, &n);
    buf_drop(&kept);
    buf_drop(&again);
    opened_drop(&o);
}

TEST(a_second_session_takes_the_pr_from_nobody) {
    struct opened o = open_store();
    note(o.s, pr("one", "awaiting", 10));
    note(o.s, pr("two", "awaiting", 20));
    struct sproto_conversation c = conversation(o.s, "claude-one", "one");
    EXPECT_EQ(prs_len(&c), 1);
    decl_drop(&sproto_conversation_decl, &c);
    c = conversation(o.s, "claude-two", "two");
    EXPECT_EQ(prs_len(&c), 1);
    EXPECT_EQ(history_len(&c), 1);
    decl_drop(&sproto_conversation_decl, &c);
    opened_drop(&o);
}

TEST(a_read_with_no_session_links_nobody_and_keeps_a_dismissal_dismissed) {
    struct opened o = open_store();
    note(o.s, pr("one", "awaiting", 10));
    EXPECT(!note(o.s, pr("", "awaiting", 20)));
    struct sproto_conversation c = conversation(o.s, "claude-one", "one");
    CHECK_EQ(prs_len(&c), 1);
    EXPECT_EQ(c.prs.value.items[0].updated, 10);
    decl_drop(&sproto_conversation_decl, &c);
    struct sstore_open_prs open;
    sstore_unfinished(o.s, alloc_heap(), &open);
    CHECK_EQ(open.len, 1);
    EXPECT_EQ(open.items[0].sessions.len, 1);
    sstore_open_prs_drop(&open);
    EXPECT(note(o.s, pr("", "merged", 30))); // a real change reported none
    c = conversation(o.s, "claude-one", "one");
    CHECK_EQ(prs_len(&c), 1);
    CHECK_EQ(history_len(&c), 2);
    EXPECT_STR_EQ(B(c.prs.value.items[0].state), STR("merged"));
    EXPECT_EQ(c.prs.value.items[0].updated, 10);
    EXPECT_EQ(c.history.value.items[1].updated, 30);
    decl_drop(&sproto_conversation_decl, &c);
    sstore_unfinished(o.s, alloc_heap(), &open);
    EXPECT_EQ(open.len, 0); // a merged PR is still listed as open
    sstore_open_prs_drop(&open);
    opened_drop(&o);
}

TEST(history_is_bounded) {
    struct opened o = open_store();
    size_t kept = SSTORE_HISTORY_KEPT;
    for (size_t i = 0; i < kept + 5; i++) {
        struct sproto_note n = pr("one", "awaiting", (int64_t)i);
        buf_clear(&n.detail);
        for (size_t k = 0; k < i % 7; k++) {
            buf_put_byte(&n.detail, 'x');
        }
        buf_put_byte(&n.detail, (char)('a' + i % 26));
        note(o.s, n);
    }
    struct sproto_conversation c = conversation(o.s, "c", "one");
    EXPECT_EQ(history_len(&c), kept);
    decl_drop(&sproto_conversation_decl, &c);
    opened_drop(&o);
}

TEST(save_refuses_a_stale_version) {
    struct opened o = open_store();
    EXPECT(save(o.s, "c", 0, "1"));  // first save refused
    EXPECT(!save(o.s, "c", 0, "2")); // a save from a stale read went through
    opened_drop(&o);
}




// anvil's place and the PR it links come from a read of the whole PR: they survive a restart, a
// note without a read keeps them, and any side panel finds the PR by its URL.
TEST(the_place_in_line_is_kept_and_the_pr_found_by_url) {
    struct opened o = open_store();
    struct sproto_note n = pr("", "awaiting", 10);
    set(&n.head, "abc");
    set(&n.queue, "2nd in line, behind #7: X");
    set(&n.ahead, "https://x/7");
    bool changed = false;
    struct error err;
    must(sstore_note(o.s, &n, &changed, &err), &err);
    note(o.s, pr("", "awaiting", 20));
    struct sproto_note got;
    CHECK(sstore_pr(o.s, STR("https://x/1"), alloc_heap(), &got));
    EXPECT_STR_EQ(B(got.queue), B(n.queue));
    EXPECT_STR_EQ(B(got.ahead), B(n.ahead));
    decl_drop(&sproto_note_decl, &got);
    EXPECT(!sstore_pr(o.s, STR("https://x/2"), alloc_heap(), &got));
    decl_drop(&sproto_note_decl, &n);
    opened_drop(&o);
}



// A release record goes on a work package without claude-harness's layout marks (the Go's
// `(?m)^<!--.*-->\n?`), trimmed.
TEST(a_ticket_text_drops_the_layout_marks) {
    struct buf out = fresh();
    sstore_ticket_text(STR("<!-- a -->\nkept <!-- not -->\n<!-- b --> after\n<!-- c -->"), &out);
    EXPECT_STR_EQ(B(out), STR("kept <!-- not -->\n after"));
    buf_drop(&out);
}

// What a wait on o/r hears.
struct waiter {
    struct sstore_server *sv;
    uint64_t mark;
    struct platform_queue *got;
};

static uint64_t wait_for(struct sstore_server *sv, uint64_t seq, int64_t seconds) {
    struct sproto_wait_request r = {.repo = fresh(), .seq = seq, .seconds = seconds};
    buf_put(&r.repo, STR("o/r"));
    uint64_t n = sstore_server_wait(sv, &r);
    decl_drop(&sproto_wait_request_decl, &r);
    return n;
}

static void wait_run(void *arg) {
    struct waiter *w = arg;
    uint64_t n = wait_for(w->sv, w->mark, 30);
    (void)platform_queue_send(w->got, &n);
}

TEST(wait_wakes_on_news_and_not_on_another_repo) {
    struct opened o = open_store();
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    struct waiter w = {
        .sv = sv, .mark = sstore_server_mark(sv, STR("o/r")), .got = platform_queue_new(alloc_heap(), sizeof(uint64_t))};
    struct platform_thread *t;
    struct error err;
    must(platform_thread_start(wait_run, &w, 0, "wait", &t, &err), &err);
    sstore_server_bump(sv, STR("o/other"));
    uint64_t got = 0;
    EXPECT(platform_queue_recv_ms(w.got, &got, 50) == platform_recv_timeout);
    sstore_server_bump(sv, STR("o/r"));
    CHECK(platform_queue_recv_ms(w.got, &got, 5000) == platform_recv_got);
    platform_thread_join(t);
    EXPECT(got != w.mark);
    uint64_t before = sstore_server_mark(sv, STR("o/r"));
    sstore_server_bump(sv, STR(""));
    EXPECT(wait_for(sv, before, 30) != before); // a reconnect must wake every wait
    uint64_t now = sstore_server_mark(sv, STR("o/r"));
    EXPECT(wait_for(sv, now, 0) == now);
    platform_queue_unref(w.got);
    sstore_server_free(sv);
    opened_drop(&o);
}

TEST(a_call_reaches_the_owner) {
    struct opened o = open_store();
    struct sstore_server *sv = serving_start(o.s, nullptr);
    struct buf params = fresh();
    struct sproto_note n = pr("one", "awaiting", 10);
    decl_json_write(&sproto_note_decl, &n, decl_json_compact, &params);
    decl_drop(&sproto_note_decl, &n);
    struct error err;
    must(sproto_call(STR("note"), B(params), nullptr, nullptr, alloc_heap(), &err), &err);
    struct sproto_conversation c = {0};
    must(sproto_call(STR("conversation"), STR("{\"ID\":\"claude-one\",\"Session\":\"one\"}"),
                     &sproto_conversation_decl, &c, alloc_heap(), &err),
         &err);
    CHECK(c.prs.some && c.prs.value.len == 1);
    EXPECT_STR_EQ(B(c.prs.value.items[0].title), STR("T"));
    decl_drop(&sproto_conversation_decl, &c);
    EXPECT(sproto_call(STR("nonsense"), STR("null"), nullptr, nullptr, alloc_heap(), &err) != status_ok);
    EXPECT_CONTAINS(error_text(&err), "nonsense");
    buf_drop(&params);
    serving_stop(sv);
    opened_drop(&o);
}

// A wait on an ended server returns where its repo stands, as one whose owner goes does.
TEST(a_wait_returns_when_the_server_ends) {
    struct opened o = open_store();
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    struct waiter w = {
        .sv = sv, .mark = sstore_server_mark(sv, STR("o/r")), .got = platform_queue_new(alloc_heap(), sizeof(uint64_t))};
    struct platform_thread *t;
    struct error err;
    must(platform_thread_start(wait_run, &w, 0, "wait", &t, &err), &err);
    uint64_t got = 0;
    EXPECT(platform_queue_recv_ms(w.got, &got, 50) == platform_recv_timeout);
    sstore_server_end(sv);
    CHECK(platform_queue_recv_ms(w.got, &got, 5000) == platform_recv_got);
    EXPECT_EQ(got, w.mark);
    platform_thread_join(t);
    EXPECT_EQ(wait_for(sv, w.mark, 30), w.mark);
    platform_queue_unref(w.got);
    sstore_server_free(sv);
    opened_drop(&o);
}

// A save carries the state as Go's []byte, base64, as conversation answers it: the
// store keeps the bytes, and a state that isn't base64 is refused with Go's words.
TEST(a_saved_state_reads_back_as_it_was_sent) {
    struct opened o = open_store();
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    struct buf state = fresh();
    sproto_bytes_encode(STR("{\"focus\":{\"team\":\"x\"}}"), &state);
    struct buf params = fresh();
    buf_format(&params, "{\"ID\":\"claude-one\",\"Version\":0,\"State\":\"%.*s\"}", (int)state.len, state.ptr);
    struct buf saved = answer(sv, "save", B(params));
    EXPECT_STR_EQ(B(saved), STR("true"));
    struct sproto_conversation c = conversation(o.s, "claude-one", "one");
    struct buf back = state_of(&c);
    EXPECT_STR_EQ(B(back), STR("{\"focus\":{\"team\":\"x\"}}"));
    struct buf result = fresh();
    struct error err;
    EXPECT(sstore_server_dispatch(sv, STR("save"), STR("{\"ID\":\"claude-one\",\"Version\":1,\"State\":\"{x\"}"),
                                  &result, &err) != status_ok);
    EXPECT_STR_EQ(error_text(&err), STR("illegal base64 data at input byte 0"));
    buf_drop(&result);
    buf_drop(&back);
    decl_drop(&sproto_conversation_decl, &c);
    buf_drop(&saved);
    buf_drop(&params);
    buf_drop(&state);
    sstore_server_free(sv);
    opened_drop(&o);
}

// An unknown method is named as Go's %q names it: escapes, a bad byte as \x, a hidden rune as \u,
// and the rest (U+FFFD written out too) as it is.
TEST(an_unknown_method_is_quoted_as_go_quotes_it) {
    struct buf q = fresh();
    sstore_go_quote(STR("a\"\\\n\x01\x7f\xff\xc3\xa9\xef\xbf\xbd\xe2\x80\x8b\xed\xa0\x80\xe2\x80"), &q);
    EXPECT_STR_EQ(B(q), STR("\"a\\\"\\\\\\n\\x01\\x7f\\xff\xc3\xa9\xef\xbf\xbd\\u200b\\xed\\xa0\\x80\\xe2\\x80\""));
    buf_drop(&q);
}

// A wait with no time left, or with news already, only looks.
TEST(a_wait_with_no_time_only_looks) {
    struct opened o = open_store();
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    uint64_t mark = sstore_server_mark(sv, STR("o/r"));
    uint64_t start = platform_timer_ms();
    EXPECT_EQ(wait_for(sv, mark, 0), mark);
    uint64_t moved = sstore_server_moved(sv);
    EXPECT(!sstore_server_wait_moved(sv, moved, 0));
    sstore_server_bump(sv, STR("o/r"));
    EXPECT(wait_for(sv, mark, 30) != mark);
    EXPECT(sstore_server_wait_moved(sv, moved, 30000));
    CHECK(platform_timer_ms() - start < 2000);
    sstore_server_free(sv);
    opened_drop(&o);
}
