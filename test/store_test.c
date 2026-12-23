// store_test.go, as the Rust carried it over (tests/store_test.rs), with a test of the answer's
// line as it goes out.
#include "serving.h"

static bool save(struct sstore_store *s, const char *id, int64_t version, const char *state) {
    return sstore_save(s, str_from(id), version, str_from(state));
}

static struct sproto_conversation conversation(struct sstore_store *s, const char *id) {
    struct sproto_conversation c;
    sstore_conversation(s, str_from(id), alloc_heap(), &c);
    return c;
}

// The conversation's state, decoded from the base64 its JSON holds.
static struct buf state_of(const struct sproto_conversation *c) {
    struct buf out = fresh();
    struct error err;
    if (c->state.some) must(sproto_bytes_decode(B(c->state.value), &out, &err), &err);
    return out;
}

// Stands for strip's own: both states, the newer first.
static bool beside(str newer, str older, struct buf *out) {
    if (str_eq(older, STR("bad"))) return false;
    buf_put(out, newer);
    buf_put(out, older);
    return true;
}

// A state saved before the window said what it kept: what was kept is laid under it, a save from before that is
// refused, and a kept state that doesn't read leaves the newer, with the lines waiting put back.
TEST(what_a_window_kept_is_laid_under_a_state_saved_since) {
    struct opened o = open_store();
    struct error err;
    EXPECT(!sstore_holds(o.s, STR("one")));
    CHECK(save(o.s, "claude-one", 0, "new"));
    EXPECT(sstore_holds(o.s, STR("one")));
    must(sstore_take(o.s, STR("one"), STR("{\"version\":4,\"state\":\"old\"}"), beside, &err), &err);
    struct sproto_conversation c = conversation(o.s, "claude-one");
    EXPECT_EQ(c.version, 5);
    struct buf state = state_of(&c);
    EXPECT_STR_EQ(B(state), STR("newold"));
    buf_drop(&state);
    decl_drop(&sproto_conversation_decl, &c);
    EXPECT(!save(o.s, "claude-one", 1, "newer"));
    EXPECT(sstore_take(o.s, STR("one"),
                       STR("{\"version\":9,\"state\":\"bad\",\"lines\":[{\"text\":\"waits\",\"at\":5}]}"), beside,
                       &err) == status_failed);
    c = conversation(o.s, "claude-one");
    EXPECT_EQ(c.version, 5);
    decl_drop(&sproto_conversation_decl, &c);
    struct sstore_tell t;
    CHECK(sstore_next(o.s, STR("one"), alloc_heap(), &t));
    EXPECT_STR_EQ(B(t.text), STR("waits"));
    sstore_tell_drop(&t);
    opened_drop(&o);
}

// What a session's window keeps, given back to a store that starts empty: nothing of the session's is
// lost, and giving it again says the same; once the window closes, the session's part goes.
TEST(a_session_is_given_back_whole) {
    struct opened o = open_store();
    struct error err;
    CHECK(sstore_save(o.s, STR("claude-one"), 0, STR("{\"focus\":{\"team\":\"x\"}}")));
    sstore_ask(o.s, STR("one"), STR("look again"));
    struct buf kept = fresh();
    sstore_keep(o.s, STR("one"), &kept);
    opened_drop(&o);

    o = open_store();
    must(sstore_take(o.s, STR("one"), B(kept), beside, &err), &err);
    struct buf again = fresh();
    sstore_keep(o.s, STR("one"), &again);
    EXPECT_STR_EQ(B(again), B(kept));
    struct sstore_tell t;
    CHECK(sstore_next(o.s, STR("one"), alloc_heap(), &t));
    EXPECT_STR_EQ(B(t.text), STR("look again"));
    EXPECT(sstore_told(o.s, &t));
    sstore_tell_drop(&t);
    EXPECT(!sstore_next(o.s, STR("one"), alloc_heap(), &t));

    sstore_end(o.s, STR("one"));
    struct sproto_conversation c = conversation(o.s, "claude-one");
    EXPECT_EQ(c.version, 0);
    EXPECT(!c.state.some);
    decl_drop(&sproto_conversation_decl, &c);
    buf_drop(&kept);
    buf_drop(&again);
    opened_drop(&o);
}

// A line kept with no time was sent back before any session was woken: it is never the next thing a session hears, it
// is kept until it is on its card, and one sent back now is heard beside it.
TEST(a_line_kept_with_no_time_is_never_sent_by_itself) {
    struct opened o = open_store();
    struct error err;
    must(sstore_take(o.s, STR("one"), STR("{\"asks\":[\"old\"]}"), beside, &err), &err);
    struct sstore_tell t;
    EXPECT(!sstore_next(o.s, STR("one"), alloc_heap(), &t));
    sstore_ask(o.s, STR("one"), STR("new"));
    CHECK(sstore_next(o.s, STR("one"), alloc_heap(), &t));
    EXPECT_STR_EQ(B(t.text), STR("new"));
    EXPECT(sstore_told(o.s, &t));
    sstore_tell_drop(&t);
    struct buf kept = fresh();
    sstore_keep(o.s, STR("one"), &kept);
    EXPECT_STR_EQ(B(kept), STR("{\"asks\":[\"old\"]}"));
    CHECK(sstore_unsent(o.s, STR("one"), alloc_heap(), &t));
    EXPECT_STR_EQ(B(t.text), STR("old"));
    EXPECT(sstore_told(o.s, &t));
    sstore_tell_drop(&t);
    EXPECT(!sstore_unsent(o.s, STR("one"), alloc_heap(), &t));
    buf_drop(&kept);
    opened_drop(&o);
}

// A line being sent is kept so: the owner after this one never sends it, and says it isn't known whether it was heard.
TEST(a_line_being_sent_as_the_owner_ended_is_not_sent_again) {
    struct opened o = open_store();
    struct error err;
    struct sstore_tell t;
    sstore_ask(o.s, STR("one"), STR("first"));
    CHECK(sstore_next(o.s, STR("one"), alloc_heap(), &t));
    sstore_begin(o.s, &t);
    sstore_ask(o.s, STR("one"), STR("second"));
    struct buf kept = fresh();
    sstore_keep(o.s, STR("one"), &kept);
    sstore_refused(o.s, &t);
    sstore_tell_drop(&t);
    CHECK(sstore_next(o.s, STR("one"), alloc_heap(), &t));
    EXPECT_STR_EQ(B(t.text), STR("first\n\nsecond"));
    sstore_tell_drop(&t);
    opened_drop(&o);

    o = open_store();
    must(sstore_take(o.s, STR("one"), B(kept), beside, &err), &err);
    CHECK(sstore_next(o.s, STR("one"), alloc_heap(), &t));
    EXPECT_STR_EQ(B(t.text), STR("second"));
    sstore_tell_drop(&t);
    CHECK(sstore_unsent(o.s, STR("one"), alloc_heap(), &t));
    EXPECT(t.unsure);
    EXPECT_STR_EQ(B(t.text), STR("first"));
    EXPECT(sstore_told(o.s, &t));
    sstore_tell_drop(&t);
    EXPECT(!sstore_unsent(o.s, STR("one"), alloc_heap(), &t));
    CHECK(sstore_next(o.s, STR("one"), alloc_heap(), &t));
    sstore_tell_drop(&t);
    buf_drop(&kept);
    opened_drop(&o);
}

TEST(save_refuses_a_stale_version) {
    struct opened o = open_store();
    EXPECT(save(o.s, "c", 0, "1"));  // first save refused
    EXPECT(!save(o.s, "c", 0, "2")); // a save from a stale read went through
    opened_drop(&o);
}

TEST(a_call_reaches_the_owner) {
    struct opened o = open_store();
    struct sstore_server *sv = serving_start(o.s, nullptr);
    struct error err;
    must(sproto_call(STR("ask"), STR("{\"session\":\"one\",\"text\":\"look\"}"), nullptr, nullptr, alloc_heap(), &err),
         &err);
    struct sstore_tell t;
    CHECK(sstore_next(o.s, STR("one"), alloc_heap(), &t));
    EXPECT_STR_EQ(B(t.text), STR("look"));
    sstore_tell_drop(&t);
    EXPECT(sproto_call(STR("nonsense"), STR("null"), nullptr, nullptr, alloc_heap(), &err) != status_ok);
    EXPECT_CONTAINS(error_text(&err), "nonsense");
    serving_stop(sv);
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
    struct sproto_conversation c = conversation(o.s, "claude-one");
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

// A wait for news with no time only looks; a bump is news, and the server's end returns it at once.
TEST(a_wait_for_news_looks_and_ends) {
    struct opened o = open_store();
    struct sstore_server *sv;
    sstore_server_new(o.s, nullptr, &sv);
    uint64_t start = platform_timer_ms();
    uint64_t moved = sstore_server_moved(sv);
    EXPECT(!sstore_server_wait_moved(sv, moved, 0));
    sstore_server_bump(sv);
    EXPECT(sstore_server_wait_moved(sv, moved, 600'000));
    moved = sstore_server_moved(sv);
    sstore_server_end(sv);
    EXPECT(!sstore_server_wait_moved(sv, moved, 600'000));
    CHECK(platform_timer_ms() - start < 60'000);
    sstore_server_free(sv);
    opened_drop(&o);
}
