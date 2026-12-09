// The server that answers strip-protocol's call: the Go's server.go, hold.go, holdpost.go and
// wakehook.go, as server.rs carried them.
#include "internal.h"
#include <stdatomic.h>

// ---- the server's state

// A repo's count of events.
struct sv_seq {
    struct buf key;
    uint64_t n;
};

// A hold on a session's window, by its id, which only grows.
struct sv_hold {
    uint64_t id;
    struct buf session;
    struct buf label;
};

// A pr-wake hook waiting on its connection for the session's next wake: answered once, by a wake,
// a newer hook, or its connection ending.
struct sv_hook {
    struct platform_stream stream;
    struct platform_mutex mu;
    struct platform_cond done;
    bool answered;
    _Atomic size_t refs;
};

struct sv_wake {
    struct buf key;
    struct sv_hook *hook;
};

struct sstore_server {
    struct sstore_store *store;
    struct sstore_hooks hooks;
    struct platform_mutex mu;
    struct platform_cond bumped;
    struct platform_cond quiet; // a connection's thread ended
    struct {
        struct allocator *a;
        struct sv_seq *items;
        size_t len;
        size_t cap;
    } seqs;
    uint64_t all;
    struct {
        struct allocator *a;
        struct sv_hold *items;
        size_t len;
        size_t cap;
    } holds;
    uint64_t hold_seq;
    struct {
        struct allocator *a;
        struct sv_wake *items;
        size_t len;
        size_t cap;
    } wakes;
    uint64_t moved;
    // The connections being answered, which freeing the server ends.
    struct {
        struct allocator *a;
        struct platform_stream *items;
        size_t len;
        size_t cap;
    } streams;
    size_t conns;
    bool closing;
};

void sstore_server_new(struct sstore_store *store, const struct sstore_hooks *hooks, struct sstore_server **out) {
    struct sstore_server *sv = ALLOC(alloc_heap(), struct sstore_server, 1);
    *sv = (struct sstore_server){.store = store};
    if (hooks != nullptr) sv->hooks = *hooks;
    platform_mutex_init(&sv->mu);
    platform_cond_init(&sv->bumped);
    platform_cond_init(&sv->quiet);
    *out = sv;
}

static struct sv_hook *sv_hook_ref(struct sv_hook *h) {
    atomic_fetch_add(&h->refs, 1);
    return h;
}

static void sv_hook_unref(struct sv_hook *h) {
    if (atomic_fetch_sub(&h->refs, 1) != 1) return;
    platform_cond_finish(&h->done);
    platform_mutex_finish(&h->mu);
    ALLOC_DROP(alloc_heap(), h, 1);
}

void sstore_server_free(struct sstore_server *sv) {
    if (sv == nullptr) return;
    platform_mutex_lock(&sv->mu);
    sv->closing = true;
    for (size_t i = 0; i < sv->streams.len; i++) {
        platform_stream_shutdown(sv->streams.items[i]);
    }
    platform_cond_broadcast(&sv->bumped);
    while (sv->conns > 0) {
        platform_cond_wait(&sv->quiet, &sv->mu);
    }
    platform_mutex_unlock(&sv->mu);
    for (size_t i = 0; i < sv->seqs.len; i++) {
        buf_drop(&sv->seqs.items[i].key);
    }
    for (size_t i = 0; i < sv->holds.len; i++) {
        buf_drop(&sv->holds.items[i].session);
        buf_drop(&sv->holds.items[i].label);
    }
    for (size_t i = 0; i < sv->wakes.len; i++) {
        buf_drop(&sv->wakes.items[i].key);
        sv_hook_unref(sv->wakes.items[i].hook);
    }
    if (sv->seqs.items != nullptr) ALLOC_DROP(sv->seqs.a, sv->seqs.items, sv->seqs.cap);
    if (sv->holds.items != nullptr) ALLOC_DROP(sv->holds.a, sv->holds.items, sv->holds.cap);
    if (sv->wakes.items != nullptr) ALLOC_DROP(sv->wakes.a, sv->wakes.items, sv->wakes.cap);
    if (sv->streams.items != nullptr) ALLOC_DROP(sv->streams.a, sv->streams.items, sv->streams.cap);
    platform_cond_finish(&sv->quiet);
    platform_cond_finish(&sv->bumped);
    platform_mutex_finish(&sv->mu);
    ALLOC_DROP(alloc_heap(), sv, 1);
}

// ---- the wire

// Go's Encoder with SetEscapeHTML(true), as the Go server wrote its answers: <, > and & as
// <, > and &, and U+2028 and U+2029 escaped. JSON holds them only inside strings,
// so escaping them in the whole text is escaping them there.
static void sv_escape_html(str in, struct buf *out) {
    for (size_t i = 0; i < in.len; i++) {
        unsigned char c = (unsigned char)in.ptr[i];
        if (c == '<') {
            buf_put(out, STR("\\u003c"));
        } else if (c == '>') {
            buf_put(out, STR("\\u003e"));
        } else if (c == '&') {
            buf_put(out, STR("\\u0026"));
        } else if (c == 0xE2 && i + 2 < in.len && (unsigned char)in.ptr[i + 1] == 0x80 &&
                   ((unsigned char)in.ptr[i + 2] == 0xA8 || (unsigned char)in.ptr[i + 2] == 0xA9)) {
            buf_put(out, (unsigned char)in.ptr[i + 2] == 0xA8 ? STR("\\u2028") : STR("\\u2029"));
            i += 2;
        } else {
            buf_put_byte(out, (char)c);
        }
    }
}

// Writes the answer, result (JSON) when ok and the error otherwise, as one line, within ms when it
// isn't 0.
STATUS static enum status sv_respond(struct platform_stream s, bool ok, str text, uint64_t ms, struct error *err) {
    struct sproto_response r = {0};
    if (ok) {
        r.result.some = true;
        buf_init(&r.result.value, alloc_heap());
        buf_put(&r.result.value, text);
    } else {
        buf_init(&r.error, alloc_heap());
        buf_put(&r.error, text);
    }
    struct buf json;
    struct buf line;
    buf_init(&json, alloc_heap());
    buf_init(&line, alloc_heap());
    decl_json_write(&sproto_response_decl, &r, decl_json_compact, &json);
    sv_escape_html(buf_str(&json), &line);
    buf_put_byte(&line, '\n');
    enum status st = status_ok;
    if (ms == 0) {
        st = platform_stream_write_all(s, buf_str(&line), err);
    } else {
        size_t sent = 0;
        enum platform_stream_failure why = platform_stream_other;
        st = platform_stream_write_within(s, buf_str(&line), ms, &sent, &why, err);
    }
    buf_drop(&line);
    buf_drop(&json);
    decl_drop(&sproto_response_decl, &r);
    return st;
}

static bool sv_blank(str s) {
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] != ' ' && s.ptr[i] != '\t' && s.ptr[i] != '\r' && s.ptr[i] != '\n') return false;
    }
    return true;
}

STATUS enum status sstore_unmarshal(const struct decl_type *type, str params, void *value, struct error *err) {
    size_t start = 0;
    size_t end = params.len;
    while (start < end && sv_blank(str_slice(params, start, 1))) {
        start++;
    }
    while (end > start && sv_blank(str_slice(params, end - 1, 1))) {
        end--;
    }
    str t = str_slice(params, start, end - start);
    if (t.len == 0) {
        error_set(err, "unexpected end of JSON input");
        return status_failed;
    }
    if (str_eq(t, STR("null"))) return status_ok;
    return decl_json_read(type, t, value, alloc_heap(), err);
}

// Reads the first request on s into out, as Go's json.Decoder reads the first value; one that
// doesn't read is waited on until a line of it has come, as a request is one line. False when the
// connection ends first or it doesn't read.
static bool sv_read_request(struct platform_stream s, struct sproto_request *out) {
    struct allocator *heap = alloc_heap();
    struct buf got;
    buf_init(&got, heap);
    enum { CHUNK = 64 << 10 };
    char *chunk = ALLOC(heap, char, CHUNK);
    bool ok = false;
    for (;;) {
        str text = buf_str(&got);
        if (!sv_blank(text)) {
            size_t used = 0;
            bool found = false;
            struct error e;
            *out = (struct sproto_request){0};
            if (decl_json_read_next(&sproto_request_decl, text, out, &used, &found, heap, &e) == status_ok && found) {
                ok = true;
                break;
            }
            if (str_find(text, STR("\n")) < text.len) break;
        }
        size_t n = 0;
        struct error e;
        if (platform_stream_read(s, chunk, CHUNK, &n, &e) != status_ok || n == 0) break;
        buf_put(&got, (str){chunk, n});
    }
    ALLOC_DROP(heap, chunk, CHUNK);
    buf_drop(&got);
    return ok;
}

// v as JSON, appended to out.
static void sv_json_string(str v, struct buf *out) {
    struct buf b;
    buf_init(&b, alloc_heap());
    buf_put(&b, v);
    decl_json_write(&decl_string, &b, decl_json_compact, out);
    buf_drop(&b);
}

static void sv_json_bool(bool v, struct buf *out) {
    buf_put(out, v ? STR("true") : STR("false"));
}

#define SV_NULL STR("null")

// ---- events and waits

static uint64_t sv_seq(struct sstore_server *sv, str repo) {
    bool found = false;
    size_t at = SSTORE_SEARCH(sv->seqs, repo, &found);
    return (found ? sv->seqs.items[at].n : 0) + sv->all;
}

void sstore_server_bump(struct sstore_server *sv, str repo) {
    platform_mutex_lock(&sv->mu);
    if (repo.len == 0) {
        sv->all++;
    } else {
        bool found = false;
        size_t at = SSTORE_SEARCH(sv->seqs, repo, &found);
        if (!found) {
            struct sv_seq *s = SSTORE_INSERT(sv->seqs, alloc_heap(), at);
            buf_init(&s->key, alloc_heap());
            buf_put(&s->key, repo);
        }
        sv->seqs.items[at].n++;
    }
    sv->moved++;
    platform_cond_broadcast(&sv->bumped);
    platform_mutex_unlock(&sv->mu);
}

uint64_t sstore_server_mark(struct sstore_server *sv, str repo) {
    platform_mutex_lock(&sv->mu);
    uint64_t n = sv_seq(sv, repo);
    platform_mutex_unlock(&sv->mu);
    return n;
}

// Waits on bumped until moved passes moved or deadline (on the monotonic clock, in ms) comes.
static void sv_wait_past(struct sstore_server *sv, uint64_t moved, uint64_t deadline) {
    while (sv->moved == moved && !sv->closing) {
        uint64_t now = platform_timer_ms();
        if (now >= deadline) return;
        (void)platform_cond_wait_ms(&sv->bumped, &sv->mu, deadline - now);
    }
}

uint64_t sstore_server_wait(struct sstore_server *sv, const struct sproto_wait_request *w) {
    uint64_t seconds = w->seconds > 0 ? (uint64_t)w->seconds : 0;
    if (seconds > UINT64_MAX / 2000) seconds = UINT64_MAX / 2000;
    uint64_t deadline = platform_timer_ms() + seconds * 1000;
    str repo = buf_str(&w->repo);
    platform_mutex_lock(&sv->mu);
    uint64_t now = 0;
    for (;;) {
        now = sv_seq(sv, repo);
        if (now != w->seq || sv->closing || platform_timer_ms() >= deadline) break;
        sv_wait_past(sv, sv->moved, deadline);
    }
    platform_mutex_unlock(&sv->mu);
    return now;
}

uint64_t sstore_server_moved(struct sstore_server *sv) {
    platform_mutex_lock(&sv->mu);
    uint64_t m = sv->moved;
    platform_mutex_unlock(&sv->mu);
    return m;
}

bool sstore_server_wait_moved(struct sstore_server *sv, uint64_t moved, uint64_t ms) {
    platform_mutex_lock(&sv->mu);
    sv_wait_past(sv, moved, platform_timer_ms() + ms);
    bool past = sv->moved != moved;
    platform_mutex_unlock(&sv->mu);
    return past;
}

// ---- the hooks, with the Go zero Server's behaviour for one not set

static void sv_changed(struct sstore_server *sv) {
    if (sv->hooks.changed != nullptr) sv->hooks.changed(sv->hooks.context);
}

static bool sv_listening(struct sstore_server *sv) {
    return sv->hooks.listening != nullptr && sv->hooks.listening(sv->hooks.context);
}

// ---- dispatch

// The record params hold, read as type into value (zeroed by the caller).
#define SV_DECODE(type, value) sstore_unmarshal(&type##_decl, params, (value), err)

STATUS static enum status sv_note(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_note n = {0};
    if (SV_DECODE(sproto_note, &n) != status_ok) return status_failed;
    bool changed = false;
    enum status st = sstore_note(sv->store, &n, &changed, err);
    if (st == status_ok && changed) {
        sv_changed(sv);
        sstore_server_bump(sv, buf_str(&n.repo));
    }
    if (st == status_ok) buf_put(result, SV_NULL);
    decl_drop(&sproto_note_decl, &n);
    return st;
}

STATUS static enum status sv_land(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_note n = {0};
    if (SV_DECODE(sproto_note, &n) != status_ok) return status_failed;
    enum status st = sstore_hand(sv->store, &n, err);
    if (st == status_ok) {
        if (sv->hooks.handed != nullptr) sv->hooks.handed(sv->hooks.context, &n);
        sv_json_bool(sv_listening(sv), result);
    }
    decl_drop(&sproto_note_decl, &n);
    return st;
}

STATUS static enum status sv_own(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_own_request o = {0};
    if (SV_DECODE(sproto_own_request, &o) != status_ok) return status_failed;
    enum status st = sstore_own(sv->store, &o.note, buf_str(&o.session), err);
    if (st == status_ok) buf_put(result, SV_NULL);
    decl_drop(&sproto_own_request_decl, &o);
    return st;
}

STATUS static enum status sv_give(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_give_request g = {0};
    if (SV_DECODE(sproto_give_request, &g) != status_ok) return status_failed;
    enum status st = sstore_give(sv->store, &g.note, buf_str(&g.from), buf_str(&g.to), err);
    if (st == status_ok) {
        sv_changed(sv);
        sstore_server_bump(sv, buf_str(&g.note.repo));
        buf_put(result, SV_NULL);
    }
    decl_drop(&sproto_give_request_decl, &g);
    return st;
}

STATUS static enum status sv_rerun(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_rerun_request r = {0};
    if (SV_DECODE(sproto_rerun_request, &r) != status_ok) return status_failed;
    struct buf said;
    buf_init(&said, alloc_heap());
    enum status st = status_failed;
    if (sv->hooks.rerun == nullptr) {
        error_set(err, "no owner to rerun it");
    } else {
        st = sv->hooks.rerun(sv->hooks.context, &r, &said, err);
    }
    if (st == status_ok) sv_json_string(buf_str(&said), result);
    buf_drop(&said);
    decl_drop(&sproto_rerun_request_decl, &r);
    return st;
}

STATUS static enum status sv_remote_wait(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_remote_wait_request r = {0};
    if (SV_DECODE(sproto_remote_wait_request, &r) != status_ok) return status_failed;
    struct buf said;
    buf_init(&said, alloc_heap());
    enum status st = status_failed;
    if (sv->hooks.remote_wait == nullptr) {
        error_set(err, "no owner to wait on it");
    } else {
        st = sv->hooks.remote_wait(sv->hooks.context, &r, &said, err);
    }
    if (st == status_ok) sv_json_string(buf_str(&said), result);
    buf_drop(&said);
    decl_drop(&sproto_remote_wait_request_decl, &r);
    return st;
}

STATUS static enum status sv_continue(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_continue_request r = {0};
    if (SV_DECODE(sproto_continue_request, &r) != status_ok) return status_failed;
    enum status st = status_failed;
    if (r.session.len == 0) {
        error_set(err, "continuing is a session's: run it in a Claude or Codex conversation");
    } else {
        struct buf said;
        buf_init(&said, alloc_heap());
        st = sstore_choose_continue(sv->store, buf_str(&r.session), &r.note, &said, err);
        if (st == status_ok) sv_json_string(buf_str(&said), result);
        buf_drop(&said);
    }
    decl_drop(&sproto_continue_request_decl, &r);
    return st;
}

STATUS static enum status sv_approval(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_approval_request r = {0};
    if (SV_DECODE(sproto_approval_request, &r) != status_ok) return status_failed;
    enum status st = sproto_approval_check(&r, err);
    if (st == status_ok) {
        struct buf said;
        buf_init(&said, alloc_heap());
        if (sv->hooks.approval == nullptr) {
            error_set(err, "no owner to file it");
            st = status_failed;
        } else {
            st = sv->hooks.approval(sv->hooks.context, &r, &said, err);
        }
        if (st == status_ok) sv_json_string(buf_str(&said), result);
        buf_drop(&said);
    }
    decl_drop(&sproto_approval_request_decl, &r);
    return st;
}

STATUS static enum status sv_landing(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_note n = {0};
    if (SV_DECODE(sproto_note, &n) != status_ok) return status_failed;
    sv_json_bool(sstore_landing(sv->store, &n), result);
    decl_drop(&sproto_note_decl, &n);
    return status_ok;
}

STATUS static enum status sv_ask(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_ask_request a = {0};
    if (SV_DECODE(sproto_ask_request, &a) != status_ok) return status_failed;
    enum status st = sstore_ask(sv->store, buf_str(&a.session), buf_str(&a.text), err);
    if (st == status_ok) {
        sstore_server_bump(sv, STR(""));
        buf_put(result, SV_NULL);
    }
    decl_drop(&sproto_ask_request_decl, &a);
    return st;
}

STATUS static enum status sv_conversation(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_conversation_ref c = {0};
    if (SV_DECODE(sproto_conversation_ref, &c) != status_ok) return status_failed;
    struct sproto_conversation conv = {0};
    sstore_conversation(sv->store, buf_str(&c.id), buf_str(&c.session), alloc_heap(), &conv);
    decl_json_write(&sproto_conversation_decl, &conv, decl_json_compact, result);
    decl_drop(&sproto_conversation_decl, &conv);
    decl_drop(&sproto_conversation_ref_decl, &c);
    return status_ok;
}

// A request whose params are one string, read into out (which the caller drops).
STATUS static enum status sv_text_param(str params, struct buf *out, struct error *err) {
    *out = (struct buf){0};
    if (sstore_unmarshal(&decl_string, params, out, err) != status_ok) return status_failed;
    if (out->a == nullptr) buf_init(out, alloc_heap());
    return status_ok;
}

STATUS static enum status sv_pr(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct buf url;
    if (sv_text_param(params, &url, err) != status_ok) return status_failed;
    struct sproto_note n = {0};
    if (sstore_pr(sv->store, buf_str(&url), alloc_heap(), &n)) {
        decl_json_write(&sproto_note_decl, &n, decl_json_compact, result);
        decl_drop(&sproto_note_decl, &n);
    } else {
        buf_put(result, SV_NULL);
    }
    buf_drop(&url);
    return status_ok;
}

STATUS static enum status sv_save(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_save_request r = {0};
    if (SV_DECODE(sproto_save_request, &r) != status_ok) return status_failed;
    // The state is Go's []byte, base64 on the wire as conversation writes it: the store keeps its
    // bytes.
    struct buf bytes;
    buf_init(&bytes, alloc_heap());
    enum status st = status_ok;
    if (r.state.some) st = sproto_bytes_decode(buf_str(&r.state.value), &bytes, err);
    str state = buf_str(&bytes);
    bool saved = false;
    if (st == status_ok) {
        st = sstore_save(sv->store, buf_str(&r.id), r.version, r.state.some ? &state : nullptr, &saved, err);
    }
    if (st == status_ok) {
        if (saved) sv_changed(sv);
        sv_json_bool(saved, result);
    }
    buf_drop(&bytes);
    decl_drop(&sproto_save_request_decl, &r);
    return st;
}

STATUS static enum status sv_mark(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct buf repo;
    if (sv_text_param(params, &repo, err) != status_ok) return status_failed;
    struct sproto_mark m = {.seq = sstore_server_mark(sv, buf_str(&repo))};
    m.listening = sv_listening(sv);
    decl_json_write(&sproto_mark_decl, &m, decl_json_compact, result);
    buf_drop(&repo);
    return status_ok;
}

STATUS static enum status sv_wait(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_wait_request w = {0};
    if (SV_DECODE(sproto_wait_request, &w) != status_ok) return status_failed;
    buf_format(result, "%llu", (unsigned long long)sstore_server_wait(sv, &w));
    decl_drop(&sproto_wait_request_decl, &w);
    return status_ok;
}

STATUS static enum status sv_account(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_account_reading r = {0};
    if (SV_DECODE(sproto_account_reading, &r) != status_ok) return status_failed;
    bool kept = false;
    enum status st = sstore_set_account(sv->store, &r, &kept, err);
    if (st == status_ok) {
        if (kept) sv_changed(sv);
        buf_put(result, SV_NULL);
    }
    decl_drop(&sproto_account_reading_decl, &r);
    return st;
}

STATUS static enum status sv_account_reading(struct sstore_server *sv, str params, struct buf *result,
                                      struct error *err) {
    struct buf provider;
    if (sv_text_param(params, &provider, err) != status_ok) return status_failed;
    struct sproto_account_reading r = {0};
    if (sstore_account(sv->store, buf_str(&provider), alloc_heap(), &r)) {
        decl_json_write(&sproto_account_reading_decl, &r, decl_json_compact, result);
        decl_drop(&sproto_account_reading_decl, &r);
    } else {
        buf_put(result, SV_NULL);
    }
    buf_drop(&provider);
    return status_ok;
}

STATUS static enum status sv_ci(struct sstore_server *sv, struct buf *result) {
    struct sproto_ci_load l = {0};
    if (sstore_ci_load(sv->store, alloc_heap(), &l)) {
        decl_json_write(&sproto_ci_load_decl, &l, decl_json_compact, result);
        decl_drop(&sproto_ci_load_decl, &l);
    } else {
        buf_put(result, SV_NULL);
    }
    return status_ok;
}

STATUS static enum status sv_check_hold(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct buf session;
    if (sv_text_param(params, &session, err) != status_ok) return status_failed;
    if (sv->hooks.check_hold != nullptr) sv->hooks.check_hold(sv->hooks.context, buf_str(&session));
    buf_put(result, SV_NULL);
    buf_drop(&session);
    return status_ok;
}

STATUS enum status sstore_server_dispatch(struct sstore_server *sv, str method, str params, struct buf *result,
                                   struct error *err) {
    static const struct {
        const char *name;
        enum status (*answer)(struct sstore_server *sv, str params, struct buf *result, struct error *err);
    } methods[] = {
        {"note", sv_note},
        {"land", sv_land},
        {"own", sv_own},
        {"give", sv_give},
        {"rerun", sv_rerun},
        {"remote-wait", sv_remote_wait},
        {"continue", sv_continue},
        {"approval", sv_approval},
        {"landing", sv_landing},
        {"ask", sv_ask},
        {"conversation", sv_conversation},
        {"pr", sv_pr},
        {"save", sv_save},
        {"mark", sv_mark},
        {"wait", sv_wait},
        {"account", sv_account},
        {"account-reading", sv_account_reading},
        {"check-hold", sv_check_hold},
    };
    for (size_t i = 0; i < sizeof methods / sizeof methods[0]; i++) {
        if (str_eq(method, str_from(methods[i].name))) return methods[i].answer(sv, params, result, err);
    }
    if (str_eq(method, STR("changed"))) {
        sv_changed(sv);
        buf_put(result, SV_NULL);
        return status_ok;
    }
    if (str_eq(method, STR("stop"))) {
        if (sv->hooks.stop != nullptr) sv->hooks.stop(sv->hooks.context);
        buf_put(result, SV_NULL);
        return status_ok;
    }
    if (str_eq(method, STR("ci"))) return sv_ci(sv, result);
    struct buf quoted;
    buf_init(&quoted, alloc_heap());
    sstore_go_quote(method, &quoted);
    error_set(err, "no method %.*s", (int)quoted.len, quoted.ptr);
    buf_drop(&quoted);
    return status_failed;
}

// ---- holds

struct sv_release {
    struct sstore_server *sv;
    uint64_t id;
};

static void sv_release_hold(void *context) {
    struct sv_release *r = context;
    struct sstore_server *sv = r->sv;
    platform_mutex_lock(&sv->mu);
    for (size_t i = 0; i < sv->holds.len; i++) {
        if (sv->holds.items[i].id != r->id) continue;
        buf_drop(&sv->holds.items[i].session);
        buf_drop(&sv->holds.items[i].label);
        SSTORE_REMOVE(sv->holds, i);
        break;
    }
    platform_mutex_unlock(&sv->mu);
    sv_changed(sv);
    ALLOC_DROP(alloc_heap(), r, 1);
}

struct sproto_release sstore_server_hold(struct sstore_server *sv, const struct sproto_hold_request *h) {
    struct sv_release *r = ALLOC(alloc_heap(), struct sv_release, 1);
    platform_mutex_lock(&sv->mu);
    struct sv_hold *hold = DECL_PUSH(sv->holds, alloc_heap());
    hold->id = ++sv->hold_seq;
    buf_init(&hold->session, alloc_heap());
    buf_init(&hold->label, alloc_heap());
    buf_put(&hold->session, buf_str(&h->session));
    buf_put(&hold->label, buf_str(&h->label));
    *r = (struct sv_release){.sv = sv, .id = hold->id};
    platform_mutex_unlock(&sv->mu);
    sv_changed(sv);
    return (struct sproto_release){.release = sv_release_hold, .context = r};
}

void sstore_server_held(struct sstore_server *sv, str session, struct buf *out) {
    platform_mutex_lock(&sv->mu);
    for (size_t i = sv->holds.len; i > 0; i--) {
        if (str_eq(buf_str(&sv->holds.items[i - 1].session), session)) {
            buf_put(out, buf_str(&sv->holds.items[i - 1].label));
            break;
        }
    }
    platform_mutex_unlock(&sv->mu);
}

void sstore_server_waiting(struct sstore_server *sv, str session, struct buf *out) {
    size_t was = out->len;
    sstore_server_held(sv, session, out);
    if (out->len == was) sstore_waiting(sv->store, session, out);
}

// The labels of session's holds, oldest first, into labels.
static void sv_held_labels(struct sstore_server *sv, str session, struct sstore_names *labels) {
    platform_mutex_lock(&sv->mu);
    for (size_t i = 0; i < sv->holds.len; i++) {
        if (!str_eq(buf_str(&sv->holds.items[i].session), session)) continue;
        struct buf *l = DECL_PUSH(*labels, alloc_heap());
        buf_init(l, alloc_heap());
        buf_put(l, buf_str(&sv->holds.items[i].label));
    }
    platform_mutex_unlock(&sv->mu);
}

// Go regexp's \S: anything but its \s, [\t\n\f\r ].
static bool sv_non_space(str s) {
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        if (c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ') return false;
    }
    return true;
}

static bool sv_digits(str s) {
    if (s.len == 0) return false;
    for (size_t i = 0; i < s.len; i++) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9') return false;
    }
    return true;
}

// `^(?:landing|delivering) (\S+) #(\d+)$`: its repo and number.
static bool sv_land_hold(str label, str *repo, str *num) {
    str rest = {0};
    if (str_starts_with(label, STR("landing "))) {
        rest = str_slice(label, 8, label.len);
    } else if (str_starts_with(label, STR("delivering "))) {
        rest = str_slice(label, 11, label.len);
    } else {
        return false;
    }
    size_t i = str_find(rest, STR(" "));
    if (i >= rest.len) return false;
    *repo = str_slice(rest, 0, i);
    str n = str_slice(rest, i + 1, rest.len);
    if (!str_starts_with(n, STR("#"))) return false;
    *num = str_slice(n, 1, n.len);
    return repo->len > 0 && sv_non_space(*repo) && sv_digits(*num);
}

// A lowercase subcommand: `[a-z][-a-z]*`.
static bool sv_is_sub(str s) {
    if (s.len == 0 || s.ptr[0] < 'a' || s.ptr[0] > 'z') return false;
    for (size_t i = 0; i < s.len; i++) {
        if ((s.ptr[i] < 'a' || s.ptr[i] > 'z') && s.ptr[i] != '-') return false;
    }
    return true;
}

// `^(\S+(?: [a-z][-a-z]*)?) (\S+/\S+)#(\d+)$`: its command, repo and number.
static bool sv_tool_hold(str label, str *cmd, str *repo, str *num) {
    str parts[3];
    size_t count = 0;
    size_t start = 0;
    for (size_t i = 0; i <= label.len; i++) {
        if (i < label.len && label.ptr[i] != ' ') continue;
        if (count == 3) return false;
        parts[count++] = str_slice(label, start, i - start);
        start = i + 1;
    }
    str target = {0};
    if (count == 3 && sv_is_sub(parts[1])) {
        *cmd = str_slice(label, 0, parts[0].len + 1 + parts[1].len);
        target = parts[2];
    } else if (count == 2) {
        *cmd = parts[0];
        target = parts[1];
    } else {
        return false;
    }
    for (size_t i = 0; i + 1 < count; i++) {
        if (parts[i].len == 0 || !sv_non_space(parts[i])) return false;
    }
    if (!sv_non_space(target)) return false;
    size_t hash = target.len;
    for (size_t i = target.len; i > 0; i--) {
        if (target.ptr[i - 1] == '#') {
            hash = i - 1;
            break;
        }
    }
    if (hash == target.len) return false;
    *repo = str_slice(target, 0, hash);
    *num = str_slice(target, hash + 1, target.len);
    if (!sv_digits(*num)) return false;
    for (size_t i = 1; i + 1 < repo->len; i++) {
        if (repo->ptr[i] == '/') return true;
    }
    return false;
}

// Go's strconv.Atoi as hold labels read it: a number out of range is its limit.
static int64_t sv_atoi(str s) {
    int64_t n = 0;
    for (size_t i = 0; i < s.len; i++) {
        int64_t d = s.ptr[i] - '0';
        if (n > (INT64_MAX - d) / 10) return INT64_MAX;
        n = n * 10 + d;
    }
    return n;
}

void sstore_hold_sentence(str label, struct buf *out) {
    str repo = {0};
    str num = {0};
    if (sv_land_hold(label, &repo, &num)) {
        buf_format(out, "Waiting for %.*s #%.*s %s", (int)repo.len, repo.ptr, (int)num.len, num.ptr,
                   str_starts_with(label, STR("delivering")) ? "to be delivered" : "to land");
        return;
    }
    if (str_starts_with(label, STR("wp wait "))) {
        str ids = str_slice(label, 8, label.len);
        str f[64];
        size_t count = 0;
        size_t i = 0;
        while (i < ids.len && count < sizeof f / sizeof f[0]) {
            while (i < ids.len && !sv_non_space(str_slice(ids, i, 1))) {
                i++;
            }
            size_t start = i;
            while (i < ids.len && sv_non_space(str_slice(ids, i, 1))) {
                i++;
            }
            if (i > start) f[count++] = str_slice(ids, start, i - start);
        }
        if (count == 1) {
            buf_format(out, "Waiting for %.*s to close", (int)f[0].len, f[0].ptr);
            return;
        }
        if (count > 1) {
            buf_put(out, STR("Waiting for "));
            for (size_t k = 0; k + 1 < count; k++) {
                if (k > 0) buf_put(out, STR(", "));
                buf_put(out, f[k]);
            }
            buf_format(out, " and %.*s to close", (int)f[count - 1].len, f[count - 1].ptr);
            return;
        }
    }
    if (str_eq(label, STR("pull-request logs"))) {
        buf_put(out, STR("Following a CI job's log"));
        return;
    }
    str cmd = {0};
    if (sv_tool_hold(label, &cmd, &repo, &num)) {
        static const struct {
            const char *cmd;
            const char *before;
            const char *after;
        } said[] = {
            {"pull-request apply-watch", "Waiting for ", "'s apply"},
            {"pull-request manual-apply", "Waiting for ", "'s manual apply"},
            {"pull-request merge-watch", "Waiting for ", " to merge"},
            {"pull-request watch", "Waiting for ", "'s checks"},
            {"pull-request ready", "Waiting for ", " to be ready"},
        };
        str base = sstore_path_base(repo);
        for (size_t k = 0; k < sizeof said / sizeof said[0]; k++) {
            if (!str_eq(cmd, str_from(said[k].cmd))) continue;
            buf_format(out, "%s%.*s #%.*s%s", said[k].before, (int)base.len, base.ptr, (int)num.len, num.ptr,
                       said[k].after);
            return;
        }
    }
    buf_put(out, STR("Waiting on "));
    buf_put(out, label);
}

// The PR a hold's label names, its key into key; false for none.
static bool sv_held_pr(struct sstore_server *sv, str session, str label, struct buf *key) {
    str repo = {0};
    str num = {0};
    str cmd = {0};
    struct buf phase;
    buf_init(&phase, alloc_heap());
    bool found = false;
    if (sv_land_hold(label, &repo, &num)) {
        found = sstore_phase_of(sv->store, session, repo, sv_atoi(num), key, &phase);
    } else if (sv_tool_hold(label, &cmd, &repo, &num)) {
        found = sstore_phase_of(sv->store, session, sstore_path_base(repo), sv_atoi(num), key, &phase);
    }
    buf_drop(&phase);
    return found;
}

void sstore_server_waiting_on(struct sstore_server *sv, str session, struct sproto_clock now, struct buf *out) {
    struct allocator *heap = alloc_heap();
    struct sstore_names prs = {0};
    struct sstore_phases phases = {0};
    sstore_waiting_phases(sv->store, session, heap, &phases);
    for (size_t i = 0; i < phases.len; i++) {
        sstore_names_add(&prs, buf_str(&phases.items[i].key));
    }
    sstore_phases_drop(&phases);
    struct sstore_names remote = {0};
    sstore_remote_waits(sv->store, session, heap, &remote);
    // The sentences, kept sorted and once each: the Rust's pushed once each, then sorted.
    struct sstore_names sentences = {0};
    struct sstore_names labels = {0};
    sv_held_labels(sv, session, &labels);
    for (size_t i = 0; i < labels.len; i++) {
        struct buf key;
        buf_init(&key, heap);
        if (sv_held_pr(sv, session, buf_str(&labels.items[i]), &key)) {
            sstore_names_add(&prs, buf_str(&key));
        } else {
            struct buf sentence;
            buf_init(&sentence, heap);
            sstore_hold_sentence(buf_str(&labels.items[i]), &sentence);
            sstore_names_add(&sentences, buf_str(&sentence));
            buf_drop(&sentence);
        }
        buf_drop(&key);
    }
    sstore_names_drop(&labels);
    struct sstore_names posts = {0};
    struct sstore_names approvals = {0};
    sstore_approval_posts(sv->store, session, now, heap, &posts, &approvals);
    if (posts.len == 1 && prs.len == 0 && sentences.len == 0) {
        buf_put(out, buf_str(&posts.items[0]));
    } else if (prs.len == 1 && sentences.len == 0 && posts.len == 0) {
        str key = buf_str(&prs.items[0]);
        sstore_hold_post(sv->store, key, sstore_names_has(&remote, key), sv->hooks.hide_check, now, out);
    } else if (prs.len == 0 && sentences.len == 1 && posts.len == 0) {
        buf_put(out, buf_str(&sentences.items[0]));
    } else if (prs.len > 0 || sentences.len > 0 || posts.len > 0) {
        size_t start = out->len;
        buf_format(out, "**Waiting on %zu things**\n\n| | |\n|---|---|\n", prs.len + sentences.len + posts.len);
        for (size_t i = 0; i < approvals.len; i++) {
            buf_put(out, buf_str(&approvals.items[i]));
            buf_put_byte(out, '\n');
        }
        for (size_t i = 0; i < prs.len; i++) {
            str key = buf_str(&prs.items[i]);
            struct buf link;
            struct buf heading;
            buf_init(&link, heap);
            buf_init(&heading, heap);
            if (sstore_hold_line(sv->store, key, sstore_names_has(&remote, key), &link, &heading)) {
                buf_format(out, "| %.*s | %.*s |\n", (int)link.len, link.ptr, (int)heading.len, heading.ptr);
            }
            buf_drop(&heading);
            buf_drop(&link);
        }
        for (size_t i = 0; i < sentences.len; i++) {
            buf_put(out, STR("| "));
            sproto_table_cell(buf_str(&sentences.items[i]), out);
            buf_put(out, STR(" | |\n"));
        }
        while (out->len > start && out->ptr[out->len - 1] == '\n') {
            out->len--;
        }
    }
    sstore_names_drop(&approvals);
    sstore_names_drop(&posts);
    sstore_names_drop(&sentences);
    sstore_names_drop(&remote);
    sstore_names_drop(&prs);
}

// ---- wake hooks

// Answers h with text, once: fails "its pr-wake hook has gone" when it was answered already.
STATUS static enum status sv_hook_answer(struct sv_hook *h, str text, struct error *err) {
    platform_mutex_lock(&h->mu);
    if (h->answered) {
        platform_mutex_unlock(&h->mu);
        error_set(err, "its pr-wake hook has gone");
        return status_failed;
    }
    h->answered = true;
    struct buf result;
    buf_init(&result, alloc_heap());
    sv_json_string(text, &result);
    enum status st = sv_respond(h->stream, true, buf_str(&result), SPROTO_CALL_TIMEOUT_MS, err);
    buf_drop(&result);
    platform_cond_broadcast(&h->done);
    platform_mutex_unlock(&h->mu);
    return st;
}

static void sv_hook_gone(struct sv_hook *h) {
    platform_mutex_lock(&h->mu);
    h->answered = true;
    platform_cond_broadcast(&h->done);
    platform_mutex_unlock(&h->mu);
}

STATUS enum status sstore_server_wake_hook(struct sstore_server *sv, str session, str text, struct error *err) {
    struct sv_hook *h = nullptr;
    platform_mutex_lock(&sv->mu);
    bool found = false;
    size_t at = SSTORE_SEARCH(sv->wakes, session, &found);
    if (found) h = sv_hook_ref(sv->wakes.items[at].hook);
    platform_mutex_unlock(&sv->mu);
    if (h == nullptr) {
        error_set(err, "no pr-wake hook waits for it: its turn hasn't ended");
        return status_failed;
    }
    enum status st = sv_hook_answer(h, text, err);
    sv_hook_unref(h);
    return st;
}

// Reads h's connection until it ends, then the hook has gone.
static void sv_hook_reader(void *arg) {
    struct sv_hook *h = arg;
    char b[4096];
    for (;;) {
        size_t n = 0;
        struct error e;
        if (platform_stream_read(h->stream, b, sizeof b, &n, &e) != status_ok || n == 0) break;
    }
    sv_hook_gone(h);
}

static void sv_answer_wake(struct sstore_server *sv, struct platform_stream conn, str params) {
    struct buf session = {0};
    struct error e;
    if (sstore_unmarshal(&decl_string, params, &session, &e) != status_ok || session.len == 0) {
        (void)sv_respond(conn, false, STR("a wake needs a session"), 0, &e);
        if (session.a != nullptr) buf_drop(&session);
        return;
    }
    struct sv_hook *h = ALLOC(alloc_heap(), struct sv_hook, 1);
    *h = (struct sv_hook){.stream = conn};
    atomic_init(&h->refs, 1);
    platform_mutex_init(&h->mu);
    platform_cond_init(&h->done);
    struct sv_hook *older = nullptr;
    platform_mutex_lock(&sv->mu);
    bool found = false;
    size_t at = SSTORE_SEARCH(sv->wakes, buf_str(&session), &found);
    if (found) {
        older = sv->wakes.items[at].hook;
    } else {
        struct sv_wake *w = SSTORE_INSERT(sv->wakes, alloc_heap(), at);
        buf_init(&w->key, alloc_heap());
        buf_put(&w->key, buf_str(&session));
    }
    sv->wakes.items[at].hook = sv_hook_ref(h);
    platform_mutex_unlock(&sv->mu);
    if (older != nullptr) {
        (void)sv_hook_answer(older, STR(""), &e);
        sv_hook_unref(older);
    }
    struct platform_thread *reader = nullptr;
    if (platform_thread_start(sv_hook_reader, h, 0, "pr-wake hook", &reader, &e) != status_ok) {
        reader = nullptr;
        sv_hook_gone(h);
    }
    if (sv->hooks.hook_came != nullptr) sv->hooks.hook_came(sv->hooks.context, buf_str(&session));
    platform_mutex_lock(&h->mu);
    while (!h->answered) {
        platform_cond_wait(&h->done, &h->mu);
    }
    platform_mutex_unlock(&h->mu);
    platform_mutex_lock(&sv->mu);
    at = SSTORE_SEARCH(sv->wakes, buf_str(&session), &found);
    if (found && sv->wakes.items[at].hook == h) {
        buf_drop(&sv->wakes.items[at].key);
        SSTORE_REMOVE(sv->wakes, at);
        sv_hook_unref(h);
    }
    platform_mutex_unlock(&sv->mu);
    // The reader ends once the connection does, which ending it here makes sure of.
    platform_stream_shutdown(conn);
    if (reader != nullptr) platform_thread_join(reader);
    sv_hook_unref(h);
    buf_drop(&session);
}

static void sv_answer_hold(struct sstore_server *sv, struct platform_stream conn, str params) {
    struct sproto_hold_request h = {0};
    struct error e;
    if (sstore_unmarshal(&sproto_hold_request_decl, params, &h, &e) != status_ok || h.session.len == 0 ||
        h.label.len == 0) {
        (void)sv_respond(conn, false, STR("a hold needs a session and a label"), 0, &e);
        decl_drop(&sproto_hold_request_decl, &h);
        return;
    }
    struct sproto_release release = sstore_server_hold(sv, &h);
    if (sv_respond(conn, true, STR("true"), 0, &e) == status_ok) {
        char b[4096];
        for (;;) {
            size_t n = 0;
            if (platform_stream_read(conn, b, sizeof b, &n, &e) != status_ok || n == 0) break;
        }
    }
    release.release(release.context);
    decl_drop(&sproto_hold_request_decl, &h);
}

// ---- serving

// One connection being answered, on a thread of its own.
struct sv_conn {
    struct sstore_server *sv;
    struct platform_stream stream;
    uint32_t level;
};

// Answers conn's one request.
static void sv_answer(void *arg) {
    struct sv_conn *c = arg;
    struct sstore_server *sv = c->sv;
    struct sproto_request req = {0};
    if (sv_read_request(c->stream, &req)) {
        str method = buf_str(&req.method);
        str params = req.params.some ? buf_str(&req.params.value) : STR("");
        struct error e;
        if (c->level < PLATFORM_INTEGRITY_MEDIUM && sstore_low_request(method, params, &e) != status_ok) {
            if (sv->hooks.refused != nullptr) sv->hooks.refused(sv->hooks.context, method, error_text(&e));
            struct error ignored;
            (void)sv_respond(c->stream, false, error_text(&e), 0, &ignored);
        } else if (str_eq(method, STR("hold"))) {
            sv_answer_hold(sv, c->stream, params);
        } else if (str_eq(method, STR("wake"))) {
            sv_answer_wake(sv, c->stream, params);
        } else {
            struct buf result;
            buf_init(&result, alloc_heap());
            bool ok = sstore_server_dispatch(sv, method, params, &result, &e) == status_ok;
            struct error ignored;
            (void)sv_respond(c->stream, ok, ok ? buf_str(&result) : error_text(&e), 0, &ignored);
            buf_drop(&result);
        }
        decl_drop(&sproto_request_decl, &req);
    }
    platform_stream_shutdown(c->stream);
    platform_mutex_lock(&sv->mu);
    for (size_t i = 0; i < sv->streams.len; i++) {
        if (sv->streams.items[i].socket != c->stream.socket) continue;
        sv->streams.items[i] = sv->streams.items[sv->streams.len - 1];
        sv->streams.len--;
        break;
    }
    platform_stream_close(&c->stream);
    ALLOC_DROP(alloc_heap(), c, 1);
    sv->conns--;
    platform_cond_broadcast(&sv->quiet);
    platform_mutex_unlock(&sv->mu);
}

STATUS enum status sstore_server_serve(struct sstore_server *sv, struct sstore_listener *l, struct error *err) {
    for (;;) {
        struct platform_stream conn = {.socket = -1};
        bool none = false;
        if (sstore_listener_accept(l, &conn, &none, err) != status_ok) return status_failed;
        if (none) return status_ok;
        struct sv_conn *c = ALLOC(alloc_heap(), struct sv_conn, 1);
        *c = (struct sv_conn){.sv = sv, .stream = conn, .level = platform_unix_peer_integrity(conn)};
        platform_mutex_lock(&sv->mu);
        *DECL_PUSH(sv->streams, alloc_heap()) = conn;
        sv->conns++;
        platform_mutex_unlock(&sv->mu);
        struct platform_thread *t = nullptr;
        struct error e;
        if (platform_thread_start(sv_answer, c, 0, "strip-owner answer", &t, &e) != status_ok) {
            sv_answer(c);
        } else {
            platform_thread_detach(t);
        }
    }
}

STATUS static enum status sv_local_dispatch(void *context, str method, str params, struct buf *result, struct error *err) {
    return sstore_server_dispatch(context, method, params, result, err);
}

static struct sproto_release sv_local_hold(void *context, const struct sproto_hold_request *h) {
    return sstore_server_hold(context, h);
}

struct sproto_local sstore_server_local(struct sstore_server *sv) {
    return (struct sproto_local){.dispatch = sv_local_dispatch, .hold = sv_local_hold, .context = sv};
}
