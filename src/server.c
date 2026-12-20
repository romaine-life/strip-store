// The server that answers strip-protocol's call: the Go's server.go and wakehook.go, as server.rs
// carried them.
#include "internal.h"

#include <retry.h>

// ---- the server's state

// A pr-wake hook waiting for the session's next wake, by its id, which only grows: told once, by a
// wake or a newer hook, or let go.
struct sv_wake {
    struct buf key;
    uint64_t id;
    struct sproto_wake_to to;
};

struct sstore_server {
    struct sstore_store *store;
    struct sstore_hooks hooks;
    struct platform_mutex mu;
    struct retry_ready *ready; // told at each bump and the end
    uint64_t last_id;          // the newest wake's
    struct {
        struct allocator *a;
        struct sv_wake *items;
        size_t len;
        size_t cap;
    } wakes;
    uint64_t moved;
    bool ended; // no wait waits any more
};

void sstore_server_new(struct sstore_store *store, const struct sstore_hooks *hooks, struct sstore_server **out) {
    struct sstore_server *sv = ALLOC(alloc_heap(), struct sstore_server, 1);
    *sv = (struct sstore_server){.store = store};
    if (hooks != nullptr) sv->hooks = *hooks;
    platform_mutex_init(&sv->mu);
    sv->ready = retry_ready_new();
    *out = sv;
}

void sstore_server_free(struct sstore_server *sv) {
    if (sv == nullptr) return;
    for (size_t i = 0; i < sv->wakes.len; i++) {
        buf_drop(&sv->wakes.items[i].key);
    }
    if (sv->wakes.items != nullptr) ALLOC_DROP(sv->wakes.a, sv->wakes.items, sv->wakes.cap);
    retry_ready_free(sv->ready);
    platform_mutex_finish(&sv->mu);
    ALLOC_DROP(alloc_heap(), sv, 1);
}

// ---- the requests' and answers' JSON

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

static void sv_json_bool(bool v, struct buf *out) {
    buf_put(out, v ? STR("true") : STR("false"));
}

#define SV_NULL STR("null")

// ---- bumps and their waits

void sstore_server_end(struct sstore_server *sv) {
    platform_mutex_lock(&sv->mu);
    sv->ended = true;
    platform_mutex_unlock(&sv->mu);
    retry_ready_tell(sv->ready);
}

void sstore_server_bump(struct sstore_server *sv) {
    platform_mutex_lock(&sv->mu);
    sv->moved++;
    platform_mutex_unlock(&sv->mu);
    retry_ready_tell(sv->ready);
}

uint64_t sstore_server_moved(struct sstore_server *sv) {
    platform_mutex_lock(&sv->mu);
    uint64_t m = sv->moved;
    platform_mutex_unlock(&sv->mu);
    return m;
}

// What a wait waits for: the bumps past moved, or the end.
struct sv_waiting {
    struct sstore_server *sv;
    uint64_t seq;
    uint64_t now; // the count as last looked at
};

static bool sv_past(void *context) {
    struct sv_waiting *w = context;
    platform_mutex_lock(&w->sv->mu);
    w->now = w->sv->moved;
    bool past = w->now != w->seq || w->sv->ended;
    platform_mutex_unlock(&w->sv->mu);
    return past;
}

bool sstore_server_wait_moved(struct sstore_server *sv, uint64_t moved, uint64_t ms) {
    struct sv_waiting waiting = {.sv = sv, .seq = moved};
    if (ms > UINT64_MAX / 4) ms = UINT64_MAX / 4; // far past any wait, short of the clock's end
    struct error err;
    (void)retry_ready_wait(sv->ready, STR("the strip's news"), ms, nullptr, sv_past, &waiting, &err);
    return waiting.now != moved;
}

// ---- the hooks, with the Go zero Server's behaviour for one not set

static void sv_changed(struct sstore_server *sv) {
    if (sv->hooks.changed != nullptr) sv->hooks.changed(sv->hooks.context);
}

// ---- dispatch

// The record params hold, read as type into value (zeroed by the caller).
#define SV_DECODE(type, value) sstore_unmarshal(&type##_decl, params, (value), err)

STATUS static enum status sv_ask(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_ask_request a = {0};
    if (SV_DECODE(sproto_ask_request, &a) != status_ok) return status_failed;
    sstore_ask(sv->store, buf_str(&a.session), buf_str(&a.text));
    sstore_server_bump(sv);
    buf_put(result, SV_NULL);
    decl_drop(&sproto_ask_request_decl, &a);
    return status_ok;
}

STATUS static enum status sv_conversation(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_conversation_ref c = {0};
    if (SV_DECODE(sproto_conversation_ref, &c) != status_ok) return status_failed;
    struct sproto_conversation conv = {0};
    sstore_conversation(sv->store, buf_str(&c.id), alloc_heap(), &conv);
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

STATUS static enum status sv_save(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_save_request r = {0};
    if (SV_DECODE(sproto_save_request, &r) != status_ok) return status_failed;
    // The state is Go's []byte, base64 in the JSON as conversation writes it: the store keeps its
    // bytes.
    struct buf bytes;
    buf_init(&bytes, alloc_heap());
    enum status st = status_ok;
    if (r.state.some) st = sproto_bytes_decode(buf_str(&r.state.value), &bytes, err);
    if (st == status_ok && !r.state.some) {
        error_set(err, "a conversation's save needs its state");
        st = status_failed;
    }
    if (st == status_ok) {
        bool saved = sstore_save(sv->store, buf_str(&r.id), r.version, buf_str(&bytes));
        if (saved) sv_changed(sv);
        sv_json_bool(saved, result);
    }
    buf_drop(&bytes);
    decl_drop(&sproto_save_request_decl, &r);
    return st;
}

STATUS static enum status sv_account(struct sstore_server *sv, str params, struct buf *result, struct error *err) {
    struct sproto_account_reading r = {0};
    if (SV_DECODE(sproto_account_reading, &r) != status_ok) return status_failed;
    if (sstore_set_account(sv->store, &r)) sv_changed(sv);
    buf_put(result, SV_NULL);
    decl_drop(&sproto_account_reading_decl, &r);
    return status_ok;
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
        {"ask", sv_ask},
        {"conversation", sv_conversation},
        {"save", sv_save},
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
    struct buf quoted;
    buf_init(&quoted, alloc_heap());
    sstore_go_quote(method, &quoted);
    error_set(err, "no method %.*s", (int)quoted.len, quoted.ptr);
    buf_drop(&quoted);
    return status_failed;
}

// ---- wake hooks

// What lets a wake go.
struct sv_release {
    struct sstore_server *sv;
    uint64_t id;
};

STATUS enum status sstore_server_wake_hook(struct sstore_server *sv, str session, str text, struct error *err) {
    platform_mutex_lock(&sv->mu);
    bool found = false;
    size_t at = SSTORE_SEARCH(sv->wakes, session, &found);
    bool told = false;
    if (found) {
        const struct sproto_wake_to to = sv->wakes.items[at].to;
        buf_drop(&sv->wakes.items[at].key);
        SSTORE_REMOVE(sv->wakes, at);
        told = to.told(to.context, text);
    }
    platform_mutex_unlock(&sv->mu);
    if (told) return status_ok;
    error_set(err, found ? "its pr-wake hook has gone" : "no pr-wake hook waits for it: its turn hasn't ended");
    return status_failed;
}

static void sv_release_wake(void *context) {
    struct sv_release *r = context;
    struct sstore_server *sv = r->sv;
    platform_mutex_lock(&sv->mu);
    for (size_t i = 0; i < sv->wakes.len; i++) {
        if (sv->wakes.items[i].id != r->id) continue;
        buf_drop(&sv->wakes.items[i].key);
        SSTORE_REMOVE(sv->wakes, i);
        break;
    }
    platform_mutex_unlock(&sv->mu);
    ALLOC_DROP(alloc_heap(), r, 1);
}

struct sproto_release sstore_server_wake(struct sstore_server *sv, str session, const struct sproto_wake_to *to) {
    struct sv_release *r = ALLOC(alloc_heap(), struct sv_release, 1);
    platform_mutex_lock(&sv->mu);
    bool found = false;
    size_t at = SSTORE_SEARCH(sv->wakes, session, &found);
    if (found) {
        const struct sproto_wake_to older = sv->wakes.items[at].to;
        (void)older.told(older.context, STR(""));
    } else {
        struct sv_wake *w = SSTORE_INSERT(sv->wakes, alloc_heap(), at);
        buf_init(&w->key, alloc_heap());
        buf_put(&w->key, session);
    }
    sv->wakes.items[at].id = ++sv->last_id;
    sv->wakes.items[at].to = *to;
    *r = (struct sv_release){.sv = sv, .id = sv->last_id};
    platform_mutex_unlock(&sv->mu);
    return (struct sproto_release){.release = sv_release_wake, .context = r};
}

// ---- as strip-protocol's local

STATUS static enum status sv_local_dispatch(void *context, str method, str params, struct buf *result, struct error *err) {
    return sstore_server_dispatch(context, method, params, result, err);
}

static struct sproto_release sv_local_wake(void *context, str session, const struct sproto_wake_to *to) {
    return sstore_server_wake(context, session, to);
}

static void sv_local_end(void *context) {
    sstore_server_end(context);
}

struct sproto_local sstore_server_local(struct sstore_server *sv) {
    return (struct sproto_local){
        .dispatch = sv_local_dispatch, .wake = sv_local_wake, .end = sv_local_end, .context = sv};
}
