// What a session's window keeps of it: everything only the session has, as one text its window gives
// back (claude-harness keeps it with the window's host, and loses it with the window): its
// conversation's state and the lines waiting for it.
#include "internal.h"

DECL_DESCRIBE(sstore_kept_line, SSTORE_KEPT_LINE, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(sstore_kept, SSTORE_KEPT, .defaulted = true, .null_empty = true);

static struct buf own(str s) {
    struct buf b;
    buf_init(&b, alloc_heap());
    buf_put(&b, s);
    return b;
}

static struct buf conversation_id(str session) {
    struct buf id = own(STR("claude-"));
    buf_put(&id, session);
    return id;
}

void sstore_keep(struct sstore_store *s, str session, struct buf *out) {
    struct sstore_kept k = {0};
    buf_init(&k.state, alloc_heap());
    platform_mutex_lock(&s->lock);
    struct buf id = conversation_id(session);
    bool found = false;
    size_t at = SSTORE_SEARCH(s->conversations, buf_str(&id), &found);
    if (found) {
        k.version = s->conversations.items[at].version;
        buf_put(&k.state, buf_str(&s->conversations.items[at].state));
    }
    buf_drop(&id);
    for (size_t i = 0; i < s->asks.len; i++) {
        const struct sstore_ask_rec *a = &s->asks.items[i];
        if (!str_eq(buf_str(&a->session), session)) continue;
        if (a->at == 0) {
            *DECL_PUSH(k.asks, alloc_heap()) = own(buf_str(&a->text));
        } else {
            *DECL_PUSH(k.lines, alloc_heap()) = (struct sstore_kept_line){
                .text = own(buf_str(&a->text)), .at = a->at, .begun = a->begun || a->unsure};
        }
    }
    platform_mutex_unlock(&s->lock);
    decl_json_write(&sstore_kept_decl, &k, decl_json_compact, out);
    decl_drop(&sstore_kept_decl, &k);
}

static void put_line(struct sstore_store *s, str session, str text, int64_t at, bool unsure) {
    *DECL_PUSH(s->asks, s->a) = (struct sstore_ask_rec){
        .id = ++s->last_ask, .at = at, .session = own(session), .text = own(text), .unsure = unsure};
}

bool sstore_holds(struct sstore_store *s, str session) {
    platform_mutex_lock(&s->lock);
    struct buf id = conversation_id(session);
    bool holds = false;
    (void)SSTORE_SEARCH(s->conversations, buf_str(&id), &holds);
    buf_drop(&id);
    for (size_t i = 0; i < s->asks.len && !holds; i++) holds = str_eq(buf_str(&s->asks.items[i].session), session);
    platform_mutex_unlock(&s->lock);
    return holds;
}

// Lays the kept state under the one saved since. Its version moves past both, so a save made from either's reading is
// refused and made again. False when it doesn't read: the one saved since stays as it is.
static bool lay_under(struct sstore_store *s, struct sstore_conv *c, const struct sstore_kept *k,
                      sstore_under_fn *under) {
    struct buf both;
    buf_init(&both, alloc_heap());
    bool laid = under(buf_str(&c->state), buf_str(&k->state), &both);
    if (laid) {
        struct buf id = own(buf_str(&c->id));
        sstore_put_conv(s, buf_str(&id), (c->version > k->version ? c->version : k->version) + 1, buf_str(&both));
        buf_drop(&id);
    }
    buf_drop(&both);
    return laid;
}

STATUS enum status sstore_take(struct sstore_store *s, str session, str kept, sstore_under_fn *under,
                               struct error *err) {
    struct sstore_kept k = {0};
    if (decl_json_read(&sstore_kept_decl, kept, &k, alloc_heap(), err) != status_ok) {
        decl_drop(&sstore_kept_decl, &k);
        return status_failed;
    }
    platform_mutex_lock(&s->lock);
    struct buf id = conversation_id(session);
    bool found = false;
    size_t at = SSTORE_SEARCH(s->conversations, buf_str(&id), &found);
    bool read = true;
    if (found && k.version > 0) {
        read = lay_under(s, &s->conversations.items[at], &k, under);
    } else if (k.version > 0) {
        sstore_put_conv(s, buf_str(&id), k.version, buf_str(&k.state));
    }
    buf_drop(&id);
    for (size_t i = 0; i < k.asks.len; i++) put_line(s, session, buf_str(&k.asks.items[i]), 0, false);
    for (size_t i = 0; i < k.lines.len; i++) {
        put_line(s, session, buf_str(&k.lines.items[i].text), k.lines.items[i].at, k.lines.items[i].begun);
    }
    sstore_moved(s);
    platform_mutex_unlock(&s->lock);
    decl_drop(&sstore_kept_decl, &k);
    if (!read) {
        error_set(err, "the state kept doesn't read");
        return status_failed;
    }
    return status_ok;
}

static void end_conversation(struct sstore_store *s, const char *agent, str session) {
    struct buf id = own(str_from(agent));
    buf_put(&id, session);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->conversations, buf_str(&id), &found);
    if (found) {
        buf_drop(&s->conversations.items[i].id);
        buf_drop(&s->conversations.items[i].state);
        SSTORE_REMOVE(s->conversations, i);
    }
    buf_drop(&id);
}

void sstore_end(struct sstore_store *s, str session) {
    platform_mutex_lock(&s->lock);
    end_conversation(s, "claude-", session);
    end_conversation(s, "codex-", session);
    for (size_t i = s->asks.len; i > 0; i--) {
        if (!str_eq(buf_str(&s->asks.items[i - 1].session), session)) continue;
        sstore_ask_drop(&s->asks.items[i - 1]);
        SSTORE_REMOVE(s->asks, i - 1);
    }
    platform_mutex_unlock(&s->lock);
}
