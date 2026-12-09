// store_test.go, as the Rust carried it over (tests/store_test.rs), but for its two tests of the
// server, which come with the server.
#include "support.h"

static bool save(struct sstore_store *s, const char *id, int64_t version, const char *state) {
    bool saved = false;
    struct error err;
    str text = str_from(state);
    must(sstore_save(s, str_from(id), version, &text, &saved, &err), &err);
    return saved;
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

TEST(everything_survives_a_restart) {
    struct opened o = open_store();
    note(o.s, pr("one", "awaiting", 10));
    CHECK(save(o.s, "claude-one", 0, "{\"focus\":{\"team\":\"x\"}}"));
    struct sproto_note n = pr("", "", 0);
    struct error err;
    must(sstore_set_stale(o.s, &n, true, &err), &err);
    decl_drop(&sproto_note_decl, &n);
    close_store(o.s);
    must(sstore_open(B(o.path), &o.s, &err), &err);
    struct sproto_conversation c = conversation(o.s, "claude-one", "one");
    struct buf state = state_of(&c);
    EXPECT_EQ(c.version, 1);
    EXPECT_STR_EQ(B(state), STR("{\"focus\":{\"team\":\"x\"}}"));
    CHECK_EQ(prs_len(&c), 1);
    EXPECT_STR_EQ(B(c.prs.value.items[0].state), STR("awaiting"));
    EXPECT_STR_EQ(B(c.prs.value.items[0].session), STR("one"));
    EXPECT_STR_EQ(B(c.prs.value.items[0].pane), STR("%1"));
    EXPECT_EQ(history_len(&c), 1);
    struct sstore_open_prs open;
    sstore_unfinished(o.s, alloc_heap(), &open);
    CHECK_EQ(open.len, 1);
    EXPECT(open.items[0].stale);
    EXPECT_STR_EQ(B(open.items[0].sessions.items[0]), STR("one"));
    sstore_open_prs_drop(&open);
    buf_drop(&state);
    decl_drop(&sproto_conversation_decl, &c);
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
    close_store(o.s);
    struct error err;
    must(sstore_open(B(o.path), &o.s, &err), &err);
    c = conversation(o.s, "c", "one");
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

static struct sproto_note old_note(const char *repo, int64_t n, const char *url, const char *state, int64_t updated,
                                   const char *session) {
    char json[512];
    (void)snprintf(json, sizeof json,
                   "{\"repo\":\"%s\",\"number\":%lld,\"url\":\"%s\",\"state\":\"%s\",\"updated\":%lld,"
                   "\"session\":\"%s\"}",
                   repo, (long long)n, url, state, (long long)updated, session);
    return note_json(json);
}

TEST(import_takes_links_not_state_and_removes_the_folders) {
    struct temp base = temp_new();
    write_note(JOIN(&base, "pr-strip", "o__done__1.json"), old_note("o/done", 1, "https://x/done", "merged", 5, "one"));
    write_note(JOIN(&base, "pr-strip", "o__old__2.json"), old_note("o/old", 2, "https://x/old", "awaiting", 6, "one"));
    write_note(JOIN(&base, "pr-strip", "o__none__3.json"), old_note("o/none", 3, "https://x/none", "awaiting", 7, ""));
    write_note(JOIN(&base, "pr-strip", "history", "one.jsonl"),
               old_note("o/done", 1, "https://x/done", "merged", 5, "one"));
    write_file(JOIN(&base, "tmux-strip", "claude-one.json"),
               STR("{\"focus\":{\"team\":\"kept\"},\"cleared\":{\"https://x/other\":3,\"o__done__1.json\":9}}"));
    write_file(JOIN(&base, "tmux-strip", "claude-one.json.lock"), STR(""));

    struct opened o = open_store();
    struct error err;
    must(sstore_import(o.s, B(base.path), &err), &err);
    struct sproto_conversation c = conversation(o.s, "claude-one", "one");
    EXPECT_EQ(prs_len(&c), 2);
    EXPECT_EQ(history_len(&c), 1);
    EXPECT_EQ(c.version, 1);
    struct buf state = state_of(&c);
    EXPECT_STR_EQ(B(state), STR("{\"cleared\":{\"https://x/done\":9,\"https://x/other\":3},\"focus\":{\"team\":\"kept\"}}"));
    buf_drop(&state);
    decl_drop(&sproto_conversation_decl, &c);
    struct sstore_open_prs open;
    sstore_unfinished(o.s, alloc_heap(), &open);
    CHECK_EQ(open.len, 1);
    EXPECT_STR_EQ(B(open.items[0].note.repo), STR("o/old"));
    EXPECT(open.items[0].stale);
    sstore_open_prs_drop(&open);
    struct buf dirs[2] = {JOIN(&base, "pr-strip"), JOIN(&base, "tmux-strip")};
    for (size_t i = 0; i < 2; i++) {
        EXPECT(!platform_file_exists(B(dirs[i]))); // still there
        buf_drop(&dirs[i]);
    }
    must(sstore_import(o.s, B(base.path), &err), &err); // a second start with nothing to import
    opened_drop(&o);
    temp_drop(&base);
}

TEST(import_never_overwrites_what_the_store_holds) {
    struct temp base = temp_new();
    write_note(JOIN(&base, "pr-strip", "o__r__1.json"),
               note_json("{\"host\":\"forge\",\"repo\":\"o/r\",\"number\":1,\"url\":\"https://x/1\","
                         "\"state\":\"awaiting\",\"session\":\"late\"}"));
    write_file(JOIN(&base, "tmux-strip", "claude-one.json"), STR("{\"old\":\"yes\"}"));
    struct opened o = open_store();
    note(o.s, pr("one", "merged", 10));
    (void)save(o.s, "claude-one", 0, "{\"new\":1}");
    struct error err;
    must(sstore_import(o.s, B(base.path), &err), &err);
    struct sproto_conversation c = conversation(o.s, "claude-one", "one");
    CHECK_EQ(prs_len(&c), 1);
    EXPECT_STR_EQ(B(c.prs.value.items[0].state), STR("merged"));
    struct buf state = state_of(&c);
    EXPECT_STR_EQ(B(state), STR("{\"new\":1}"));
    buf_drop(&state);
    decl_drop(&sproto_conversation_decl, &c);
    opened_drop(&o);
    temp_drop(&base);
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
    close_store(o.s);
    must(sstore_open(B(o.path), &o.s, &err), &err);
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

// Go's nil state or reading is NULL, which the columns refuse: the Go's store says so in its
// driver's words, and so does this, and neither keeps it.
TEST(a_nil_state_or_reading_is_refused_in_the_gos_words) {
    struct opened o = open_store();
    bool saved = false;
    struct error err;
    CHECK(sstore_save(o.s, STR("c"), 0, nullptr, &saved, &err) != status_ok); // a nil state was saved
    EXPECT_CSTR_EQ(err.text, "constraint failed: NOT NULL constraint failed: conversations.state (1299)");
    struct sproto_conversation c = conversation(o.s, "c", "");
    EXPECT_EQ(c.version, 0); // a refused save was kept
    decl_drop(&sproto_conversation_decl, &c);
    struct sproto_account_reading r = {0};
    must(decl_json_read(&sproto_account_reading_decl, STR("{\"provider\":\"claude\",\"observed\":1}"), &r,
                        alloc_heap(), &err),
         &err);
    bool kept = false;
    CHECK(sstore_set_account(o.s, &r, &kept, &err) != status_ok); // a nil reading was kept
    EXPECT_CSTR_EQ(err.text, "constraint failed: NOT NULL constraint failed: account.reading (1299)");
    struct sproto_account_reading got;
    EXPECT(!sstore_account(o.s, STR("claude"), alloc_heap(), &got)); // a refused reading was kept
    decl_drop(&sproto_account_reading_decl, &r);
    opened_drop(&o);
}

// A saved state whose dismissals are null keeps them null, as Go's nil map marshals.
TEST(import_keeps_a_null_cleared_null) {
    struct opened o = open_store();
    write_file(JOIN(&o.t, "old", "tmux-strip", "c-one.json"), STR("{\"cleared\":null,\"z\":1}"));
    struct buf base = JOIN(&o.t, "old");
    struct error err;
    must(sstore_import(o.s, B(base), &err), &err);
    struct sstore_states states;
    sstore_states(o.s, alloc_heap(), &states);
    CHECK_EQ(states.len, 1);
    EXPECT_STR_EQ(B(states.items[0].id), STR("c-one"));
    EXPECT_STR_EQ(B(states.items[0].state), STR("{\"cleared\":null,\"z\":1}"));
    sstore_states_drop(&states);
    buf_drop(&base);
    opened_drop(&o);
}

// A release record goes on a work package without at-claude's layout marks (the Go's
// `(?m)^<!--.*-->\n?`), trimmed.
TEST(a_ticket_text_drops_the_layout_marks) {
    struct buf out = fresh();
    sstore_ticket_text(STR("<!-- a -->\nkept <!-- not -->\n<!-- b --> after\n<!-- c -->"), &out);
    EXPECT_STR_EQ(B(out), STR("kept <!-- not -->\n after"));
    buf_drop(&out);
}
