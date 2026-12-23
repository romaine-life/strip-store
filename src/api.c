// The store's methods, as the Go's exported ones (api.rs): conversations, account readings, and the
// lines waiting for a session.
#include "internal.h"
#include "platform/core.h"

static void lock(struct sstore_store *s) {
    platform_mutex_lock(&s->lock);
}

static void unlock(struct sstore_store *s) {
    platform_mutex_unlock(&s->lock);
}

static void set_text(struct buf *b, str s) {
    buf_clear(b);
    buf_put(b, s);
}

// ---- conversations

void sstore_conversation(struct sstore_store *s, str id, struct allocator *a, struct sproto_conversation *out) {
    *out = (struct sproto_conversation){0};
    lock(s);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->conversations, id, &found);
    if (found) {
        const struct sstore_conv *c = &s->conversations.items[i];
        out->version = c->version;
        out->state.some = true;
        buf_init(&out->state.value, a);
        sproto_bytes_encode(buf_str(&c->state), &out->state.value);
    }
    unlock(s);
}

void sstore_put_conv(struct sstore_store *s, str id, int64_t version, str state) {
    bool found = false;
    size_t i = SSTORE_SEARCH(s->conversations, id, &found);
    if (!found) {
        struct sstore_conv *c = SSTORE_INSERT(s->conversations, s->a, i);
        buf_init(&c->id, s->a);
        buf_put(&c->id, id);
        buf_init(&c->state, s->a);
    }
    struct sstore_conv *c = &s->conversations.items[i];
    c->version = version;
    set_text(&c->state, state);
}

bool sstore_save(struct sstore_store *s, str id, int64_t version, str state) {
    lock(s);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->conversations, id, &found);
    int64_t held = found ? s->conversations.items[i].version : 0;
    if (held == version) {
        sstore_put_conv(s, id, version + 1, state);
        sstore_moved(s);
    }
    unlock(s);
    return held == version;
}

void sstore_states(struct sstore_store *s, struct allocator *a, struct sstore_states *out) {
    *out = (struct sstore_states){0};
    lock(s);
    for (size_t i = 0; i < s->conversations.len; i++) {
        struct sstore_state *e = DECL_PUSH(*out, a);
        buf_init(&e->id, a);
        buf_put(&e->id, buf_str(&s->conversations.items[i].id));
        buf_init(&e->state, a);
        buf_put(&e->state, buf_str(&s->conversations.items[i].state));
    }
    unlock(s);
}

void sstore_states_drop(struct sstore_states *l) {
    for (size_t i = 0; i < l->len; i++) {
        buf_drop(&l->items[i].id);
        buf_drop(&l->items[i].state);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_states){0};
}

bool sstore_rewrite(struct sstore_store *s, bool (*change)(void *context, str id, str state, struct buf *out),
                    void *context) {
    bool any = false;
    lock(s);
    struct buf next;
    buf_init(&next, alloc_heap());
    for (size_t i = 0; i < s->conversations.len; i++) {
        struct sstore_conv *c = &s->conversations.items[i];
        buf_clear(&next);
        if (!change(context, buf_str(&c->id), buf_str(&c->state), &next)) continue;
        c->version++;
        set_text(&c->state, buf_str(&next));
        any = true;
    }
    buf_drop(&next);
    if (any) sstore_moved(s);
    unlock(s);
    return any;
}

// ---- account readings

bool sstore_set_account(struct sstore_store *s, const struct sproto_account_reading *r) {
    str provider = buf_str(&r->provider);
    lock(s);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->accounts, provider, &found);
    bool newer = !found || s->accounts.items[i].reading.observed < r->observed;
    if (newer) {
        if (found) {
            decl_drop(&sproto_account_reading_decl, &s->accounts.items[i].reading);
        } else {
            struct sstore_account_rec *e = SSTORE_INSERT(s->accounts, s->a, i);
            buf_init(&e->provider, s->a);
            buf_put(&e->provider, provider);
        }
        sstore_copy(&sproto_account_reading_decl, r, &s->accounts.items[i].reading, s->a);
    }
    unlock(s);
    return newer;
}

bool sstore_account(struct sstore_store *s, str provider, struct allocator *a, struct sproto_account_reading *out) {
    lock(s);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->accounts, provider, &found);
    if (found) sstore_copy(&sproto_account_reading_decl, &s->accounts.items[i].reading, out, a);
    unlock(s);
    return found;
}

// ---- the lines waiting for a session

void sstore_ask(struct sstore_store *s, str session, str text) {
    lock(s);
    struct sstore_ask_rec *a = DECL_PUSH(s->asks, s->a);
    a->id = ++s->last_ask;
    a->at = platform_unix_ms() / 1000;
    buf_init(&a->session, s->a);
    buf_put(&a->session, session);
    buf_init(&a->text, s->a);
    buf_put(&a->text, text);
    sstore_moved(s);
    unlock(s);
}

void sstore_tell_drop(struct sstore_tell *t) {
    buf_drop(&t->session);
    buf_drop(&t->text);
    *t = (struct sstore_tell){0};
}

bool sstore_next(struct sstore_store *s, str session, struct allocator *a, struct sstore_tell *out) {
    *out = (struct sstore_tell){0};
    lock(s);
    struct buf text;
    buf_init(&text, alloc_heap());
    int64_t last = sstore_asks(s, session, &text);
    if (last != 0) {
        buf_init(&out->session, a);
        buf_put(&out->session, session);
        buf_init(&out->text, a);
        buf_put(&out->text, buf_str(&text));
        out->asks = last;
    }
    buf_drop(&text);
    unlock(s);
    return last != 0;
}

bool sstore_unsent(struct sstore_store *s, str session, struct allocator *a, struct sstore_tell *out) {
    *out = (struct sstore_tell){0};
    lock(s);
    for (size_t i = 0; i < s->asks.len && !out->unsent; i++) {
        const struct sstore_ask_rec *r = &s->asks.items[i];
        if ((r->at != 0 && !r->unsure) || !str_eq(buf_str(&r->session), session)) continue;
        buf_init(&out->session, a);
        buf_put(&out->session, session);
        buf_init(&out->text, a);
        buf_put(&out->text, buf_str(&r->text));
        out->asks = r->id;
        out->unsent = true;
        out->unsure = r->unsure;
    }
    unlock(s);
    return out->unsent;
}

// Whether a is a line of t's.
static bool told_of(const struct sstore_ask_rec *a, const struct sstore_tell *t) {
    if (!str_eq(buf_str(&a->session), buf_str(&t->session))) return false;
    return t->unsent ? a->id == t->asks : a->id <= t->asks && a->at != 0 && !a->unsure;
}

static void set_begun(struct sstore_store *s, const struct sstore_tell *t, bool begun) {
    lock(s);
    for (size_t i = 0; i < s->asks.len; i++) {
        if (told_of(&s->asks.items[i], t)) s->asks.items[i].begun = begun;
    }
    sstore_moved(s);
    unlock(s);
}

void sstore_begin(struct sstore_store *s, const struct sstore_tell *t) {
    set_begun(s, t, true);
}

void sstore_refused(struct sstore_store *s, const struct sstore_tell *t) {
    set_begun(s, t, false);
}

bool sstore_told(struct sstore_store *s, const struct sstore_tell *t) {
    if (t->asks == 0) return false;
    lock(s);
    for (size_t i = s->asks.len; i > 0; i--) {
        struct sstore_ask_rec *a = &s->asks.items[i - 1];
        if (!told_of(a, t)) continue;
        sstore_ask_drop(a);
        SSTORE_REMOVE(s->asks, i - 1);
    }
    sstore_moved(s);
    unlock(s);
    return true;
}
