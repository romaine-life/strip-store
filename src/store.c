// The records in memory (store.rs): the store's life, and the lines waiting for a session.
#include "internal.h"

int64_t sstore_asks(const struct sstore_store *s, str session, struct buf *text) {
    int64_t last = 0;
    for (size_t i = 0; i < s->asks.len; i++) {
        const struct sstore_ask_rec *a = &s->asks.items[i];
        if (a->at == 0 || a->begun || a->unsure || !str_eq(buf_str(&a->session), session)) continue;
        if (last != 0) buf_put(text, STR("\n\n"));
        last = a->id;
        buf_put(text, buf_str(&a->text));
    }
    return last;
}

void sstore_ask_drop(struct sstore_ask_rec *a) {
    buf_drop(&a->session);
    buf_drop(&a->text);
}

void sstore_moved(struct sstore_store *s) {
    if (s->moved != nullptr) s->moved(s->moved_context);
}

void sstore_on_moved(struct sstore_store *s, void (*moved)(void *context), void *context) {
    platform_mutex_lock(&s->lock);
    s->moved = moved;
    s->moved_context = context;
    platform_mutex_unlock(&s->lock);
}

struct sstore_store *sstore_new(void) {
    struct allocator *a = alloc_heap();
    struct sstore_store *s = ALLOC_ZEROED(a, struct sstore_store, 1);
    s->a = a;
    platform_mutex_init(&s->lock);
    return s;
}

void sstore_free(struct sstore_store *s) {
    if (s == nullptr) return;
    for (size_t i = 0; i < s->conversations.len; i++) {
        buf_drop(&s->conversations.items[i].id);
        buf_drop(&s->conversations.items[i].state);
    }
    if (s->conversations.cap > 0) ALLOC_DROP(s->conversations.a, s->conversations.items, s->conversations.cap);
    for (size_t i = 0; i < s->accounts.len; i++) {
        buf_drop(&s->accounts.items[i].provider);
        decl_drop(&sproto_account_reading_decl, &s->accounts.items[i].reading);
    }
    if (s->accounts.cap > 0) ALLOC_DROP(s->accounts.a, s->accounts.items, s->accounts.cap);
    for (size_t i = 0; i < s->asks.len; i++) sstore_ask_drop(&s->asks.items[i]);
    if (s->asks.cap > 0) ALLOC_DROP(s->asks.a, s->asks.items, s->asks.cap);
    platform_mutex_finish(&s->lock);
    struct allocator *a = s->a;
    ALLOC_DROP(a, s, 1);
}
