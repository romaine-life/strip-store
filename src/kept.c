// What a session's window keeps of it: everything only the session has, as one text its window gives
// back (claude-harness keeps it with the window's host, and loses it with the window). The rest, how
// each PR stands, is asked for again. The PR's note is kept as last read, without its checks, so the
// strip shows something until then.
#include "internal.h"

DECL_DESCRIBE(sstore_kept_pr, SSTORE_KEPT_PR, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(sstore_kept_grant, SSTORE_KEPT_GRANT, .defaulted = true, .null_empty = true);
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
    at = SSTORE_SEARCH(s->history, session, &found);
    for (size_t i = 0; found && i < s->history.items[at].list.len; i++) {
        sstore_copy(&sproto_note_decl, &s->history.items[at].list.items[i], DECL_PUSH(k.history, alloc_heap()),
                    alloc_heap());
    }
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        const struct buf *pane = sstore_pairs_get(&r->links, session);
        if (pane == nullptr) continue;
        const struct buf *heard = sstore_pairs_get(&r->waiters, session);
        struct sstore_kept_pr *p = DECL_PUSH(k.prs, alloc_heap());
        *p = (struct sstore_kept_pr){.owned = str_eq(buf_str(&r->owner), session),
                                     .land = r->land,
                                     .handed = r->handed,
                                     .continues = sstore_names_has(&s->continues, buf_str(&s->prs.items[i].key)),
                                     .told = sstore_names_has(&r->told, session),
                                     .waits = heard != nullptr,
                                     .delivered = r->delivery.done,
                                     .quiet = r->delivery.quiet};
        sstore_copy(&sproto_note_decl, &r->note, &p->note, alloc_heap());
        sstore_list_drop(&sproto_check_decl, &p->note.checks);
        buf_put(&p->note.pane, buf_str(pane));
        p->problem = own(buf_str(&r->problem));
        p->problem_head = own(buf_str(&r->problem_head));
        p->heard = own(heard != nullptr ? buf_str(heard) : STR(""));
    }
    for (size_t i = 0; i < s->asks.len; i++) {
        if (!str_eq(buf_str(&s->asks.items[i].session), session)) continue;
        *DECL_PUSH(k.asks, alloc_heap()) = own(buf_str(&s->asks.items[i].text));
    }
    for (size_t i = 0; i < s->approvals.len; i++) {
        const struct sstore_approval_rec *a = &s->approvals.items[i];
        if (!str_eq(buf_str(&a->session), session)) continue;
        struct sstore_kept_grant *g = DECL_PUSH(k.grants, alloc_heap());
        g->filed = a->filed;
        sstore_copy(&sstore_approval_decl, &a->a, &g->approval, alloc_heap());
        sstore_copy(&sstore_decision_decl, &a->decision, &g->decision, alloc_heap());
    }
    platform_mutex_unlock(&s->lock);
    sstore_marshal(&sstore_kept_decl, &k, out);
    decl_drop(&sstore_kept_decl, &k);
}

// One PR of session's, put back beside what has been heard of it since.
static void take_pr(struct sstore_store *s, str session, const struct sstore_kept_pr *p) {
    struct buf key;
    buf_init(&key, alloc_heap());
    sproto_note_key(&p->note, &key);
    bool known = sstore_row_at(s, buf_str(&key)) != nullptr;
    struct sstore_row *r = sstore_row_put(s, buf_str(&key));
    if (!known) {
        decl_drop(&sproto_note_decl, &r->note);
        sstore_copy(&sproto_note_decl, &p->note, &r->note, s->a);
        buf_clear(&r->note.session);
        buf_clear(&r->note.pane);
        r->delivery.done = p->delivered;
        r->delivery.quiet = p->quiet;
        // Not read since: the owner asks for it once a window holds it.
        r->stale = !sstore_row_done(r);
    }
    if (p->land && !r->land) {
        r->land = true;
        r->handed = p->handed;
        buf_put(&r->problem, buf_str(&p->problem));
        buf_put(&r->problem_head, buf_str(&p->problem_head));
    }
    sstore_pairs_set(&r->links, session, buf_str(&p->note.pane));
    if (p->waits) sstore_pairs_set(&r->waiters, session, buf_str(&p->heard));
    if (p->owned && r->owner.len == 0) buf_put(&r->owner, session);
    if (p->told && str_eq(buf_str(&r->problem), buf_str(&p->problem))) sstore_names_add(&r->told, session);
    if (p->continues) sstore_names_add(&s->continues, buf_str(&key));
    buf_drop(&key);
}

STATUS enum status sstore_take(struct sstore_store *s, str session, str kept, struct error *err) {
    struct sstore_kept k = {0};
    if (decl_json_read(&sstore_kept_decl, kept, &k, alloc_heap(), err) != status_ok) {
        decl_drop(&sstore_kept_decl, &k);
        return status_failed;
    }
    platform_mutex_lock(&s->lock);
    struct buf id = conversation_id(session);
    bool found = false;
    (void)SSTORE_SEARCH(s->conversations, buf_str(&id), &found);
    // One saved since is the newer.
    if (!found && k.version > 0) sstore_put_conv(s, buf_str(&id), k.version, buf_str(&k.state));
    buf_drop(&id);
    // The kept history first, then what came since.
    size_t at = SSTORE_SEARCH(s->history, session, &found);
    struct sstore_notes since = {0};
    if (found) {
        since = s->history.items[at].list;
        s->history.items[at].list = (struct sstore_notes){0};
    }
    for (size_t i = 0; i < k.history.len; i++) sstore_remember(s, session, &k.history.items[i]);
    for (size_t i = 0; i < since.len; i++) sstore_remember(s, session, &since.items[i]);
    sstore_notes_drop(&since);
    for (size_t i = 0; i < k.prs.len; i++) take_pr(s, session, &k.prs.items[i]);
    for (size_t i = 0; i < k.asks.len; i++) {
        struct sstore_ask_rec *a = DECL_PUSH(s->asks, s->a);
        *a = (struct sstore_ask_rec){.id = ++s->last_ask, .session = own(session), .text = own(buf_str(&k.asks.items[i]))};
    }
    for (size_t i = 0; i < k.grants.len; i++) {
        const struct sstore_kept_grant *g = &k.grants.items[i];
        struct buf key;
        buf_init(&key, alloc_heap());
        sstore_approval_key(&g->approval, &key);
        at = SSTORE_SEARCH(s->approvals, buf_str(&key), &found);
        if (found) {
            buf_drop(&key);
            continue;
        }
        struct sstore_approval_rec *a = SSTORE_INSERT(s->approvals, s->a, at);
        a->key = key;
        a->session = own(session);
        a->filed = g->filed;
        sstore_copy(&sstore_approval_decl, &g->approval, &a->a, s->a);
        sstore_copy(&sstore_decision_decl, &g->decision, &a->decision, s->a);
    }
    sstore_moved(s);
    platform_mutex_unlock(&s->lock);
    decl_drop(&sstore_kept_decl, &k);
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
    bool found = false;
    size_t at = SSTORE_SEARCH(s->history, session, &found);
    if (found) {
        buf_drop(&s->history.items[at].session);
        sstore_notes_drop(&s->history.items[at].list);
        SSTORE_REMOVE(s->history, at);
    }
    for (size_t i = s->asks.len; i > 0; i--) {
        if (!str_eq(buf_str(&s->asks.items[i - 1].session), session)) continue;
        sstore_ask_drop(&s->asks.items[i - 1]);
        SSTORE_REMOVE(s->asks, i - 1);
    }
    for (size_t i = s->approvals.len; i > 0; i--) {
        if (!str_eq(buf_str(&s->approvals.items[i - 1].session), session)) continue;
        sstore_approval_rec_drop(&s->approvals.items[i - 1]);
        SSTORE_REMOVE(s->approvals, i - 1);
    }
    for (size_t i = s->prs.len; i > 0; i--) {
        struct sstore_keyed_row *p = &s->prs.items[i - 1];
        sstore_pairs_remove(&p->row.links, session);
        sstore_pairs_remove(&p->row.waiters, session);
        // One handed over is followed to its end, with nobody on it too.
        if (p->row.links.len > 0 || p->row.waiters.len > 0 || sstore_row_in_flight(&p->row)) continue;
        sstore_names_remove(&s->continues, buf_str(&p->key));
        buf_drop(&p->key);
        sstore_row_drop(&p->row);
        SSTORE_REMOVE(s->prs, i - 1);
    }
    platform_mutex_unlock(&s->lock);
}
