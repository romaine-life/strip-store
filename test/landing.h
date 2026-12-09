// What the landing's tests share (the Rust's land_test.rs helpers): a session's window taking what
// it hasn't heard, a PR handed over, a delivery done, and SQL run on the store's database.
#ifndef SSTORE_TEST_LANDING_H
#define SSTORE_TEST_LANDING_H

#include "support.h"

// A session's window taking what it hasn't heard, "" for nothing, into a fresh buf.
[[maybe_unused]] static struct buf take(struct sstore_store *s, const char *session) {
    struct buf text = fresh();
    struct sstore_tell t;
    bool some = false;
    struct error err;
    must(sstore_next(s, str_from(session), alloc_heap(), &t, &some, &err), &err);
    if (!some) return text;
    bool marked = false;
    must(sstore_told(s, &t, &marked, &err), &err);
    if (!marked) fault("not told: %.*s", (int)t.text.len, t.text.ptr);
    buf_put(&text, B(t.text));
    sstore_tell_drop(&t);
    return text;
}

// Whether the window takes text, dropping it.
[[maybe_unused]] static bool took(struct sstore_store *s, const char *session, const char *want) {
    struct buf got = take(s, session);
    bool same = str_eq(B(got), str_from(want));
    if (!same) printf("%s took %.*s, not %s\n", session, (int)got.len, got.ptr, want);
    buf_drop(&got);
    return same;
}

[[maybe_unused]] static void hand(struct sstore_store *s, const struct sproto_note *n) {
    struct error err;
    must(sstore_hand(s, n, &err), &err);
}

// Records a copy of n.
[[maybe_unused]] static void note_copy(struct sstore_store *s, const struct sproto_note *n) {
    struct sproto_note c;
    sstore_copy(&sproto_note_decl, n, &c, alloc_heap());
    (void)note(s, c);
}

// A PR session one handed over, CI running (the caller drops it).
[[maybe_unused]] static struct sproto_note handed(struct sstore_store *s) {
    struct sproto_note n = note_json("{\"host\":\"h\",\"repo\":\"o/r\",\"number\":1,\"title\":\"t\",\"url\":\"u\","
                                     "\"state\":\"CI running\",\"detail\":\"\",\"updated\":0,\"session\":\"one\","
                                     "\"pane\":\"%1\"}");
    note_copy(s, &n);
    hand(s, &n);
    return n;
}

[[maybe_unused]] static struct sproto_delivery delivery_json(const char *json) {
    struct sproto_delivery d = {0};
    struct error err;
    must(decl_json_read(&sproto_delivery_decl, str_from(json), &d, alloc_heap(), &err), &err);
    return d;
}

// A delivery done, repo released at v1.0.1.
[[maybe_unused]] static struct sproto_delivery delivered(str repo) {
    char json[256];
    (void)snprintf(json, sizeof json,
                   "{\"done\":true,\"targets\":[{\"repo\":\"%.*s\",\"tag\":\"v1.0.1\",\"since\":0,\"released\":true,"
                   "\"followed\":true,\"done\":true}]}",
                   (int)repo.len, repo.ptr);
    return delivery_json(json);
}

// Records d (taken) as n's delivery with problem, saying whether it was news.
[[maybe_unused]] static bool deliver(struct sstore_store *s, const struct sproto_note *n, struct sproto_delivery d,
                                     const char *problem) {
    bool news = false;
    struct error err;
    must(sstore_deliver(s, n, &d, str_from(problem), &news, &err), &err);
    decl_drop(&sproto_delivery_decl, &d);
    return news;
}

[[maybe_unused]] static void exec(struct sstore_store *s, const char *sql) {
    struct error err;
    must(sstore_batch(s->db, sql, &err), &err);
}

[[maybe_unused]] static int64_t count(struct sstore_store *s, const char *sql) {
    int64_t n = 0;
    struct error err;
    must(sstore_count(s->db, sql, nullptr, 0, &n, &err), &err);
    return n;
}

// The store reopened at o's path.
[[maybe_unused]] static void reopen(struct opened *o) {
    close_store(o->s);
    o->s = nullptr;
    struct error err;
    must(sstore_open(B(o->path), &o->s, &err), &err);
}

// Whether a fresh buf holds want, dropping it.
[[maybe_unused]] static bool is(struct buf got, const char *want) {
    bool same = str_eq(B(got), str_from(want));
    if (!same) printf("got %.*s, want %s\n", (int)got.len, got.ptr, want);
    buf_drop(&got);
    return same;
}

[[maybe_unused]] static bool waiting_is(struct sstore_store *s, const char *session, const char *want) {
    struct buf out = fresh();
    sstore_waiting(s, str_from(session), &out);
    return is(out, want);
}

[[maybe_unused]] static bool owner_is(struct sstore_store *s, const struct sproto_note *n, const char *want) {
    struct buf out = fresh();
    sstore_owner(s, n, &out);
    return is(out, want);
}

// A copy of n with session, pane and state changed where given (nullptr keeps it).
[[maybe_unused]] static struct sproto_note with(const struct sproto_note *n, const char *session, const char *pane,
                                                const char *state) {
    struct sproto_note c;
    sstore_copy(&sproto_note_decl, n, &c, alloc_heap());
    if (session != nullptr) set(&c.session, session);
    if (pane != nullptr) set(&c.pane, pane);
    if (state != nullptr) set(&c.state, state);
    return c;
}

#endif
