// The store's methods, as the Go's exported ones (api.rs), up to the landing.
#include "internal.h"

static void lock(struct sstore_store *s) {
    platform_mutex_lock(&s->lock);
}

static void unlock(struct sstore_store *s) {
    platform_mutex_unlock(&s->lock);
}

static bool checks_equal(const struct sproto_note *x, const struct sproto_note *y) {
    if (x->checks.len != y->checks.len) return false;
    for (size_t i = 0; i < x->checks.len; i++) {
        if (!sstore_equal(&sproto_check_decl, &x->checks.items[i], &y->checks.items[i])) return false;
    }
    return true;
}

static void set_text(struct buf *b, str s) {
    buf_clear(b);
    buf_put(b, s);
}

// stagesOf(r.Note).put(&n): n takes r's stage times.
static void apply_stages(const struct sproto_note *r, struct sproto_note *n) {
    n->ci_started = r->ci_started;
    n->ci_finished = r->ci_finished;
    set_text(&n->merge, buf_str(&r->merge));
    set_text(&n->release, buf_str(&r->release));
    n->release_started = r->release_started;
    n->released = r->released;
    set_text(&n->release_run, buf_str(&r->release_run));
}

static void notes_copy(const struct sstore_notes *src, struct sstore_notes *dst, struct allocator *a) {
    *dst = (struct sstore_notes){0};
    for (size_t i = 0; i < src->len; i++) {
        struct sproto_note *n = DECL_PUSH(*dst, a);
        sstore_copy(&sproto_note_decl, &src->items[i], n, a);
    }
}

void sstore_put_row(struct sstore_store *s, str key, struct sstore_row *row) {
    bool found = false;
    size_t i = SSTORE_SEARCH(s->prs, key, &found);
    if (found) {
        sstore_row_drop(&s->prs.items[i].row);
    } else {
        struct sstore_keyed_row *e = SSTORE_INSERT(s->prs, s->a, i);
        buf_init(&e->key, s->a);
        buf_put(&e->key, key);
    }
    s->prs.items[i].row = *row;
}

STATUS static enum status write_note(sqlite3 *db, const struct sstore_row *next, str key, const struct sproto_note *n,
                              bool new_link, const struct sstore_names *tell, const struct sproto_note *event,
                              const struct sproto_timings *times, struct error *err) {
    if (sstore_begin(db, err) != status_ok) return status_failed;
    enum status st = sstore_write_row(db, next, err);
    if (st == status_ok && new_link) st = sstore_write_link(db, key, buf_str(&n->session), buf_str(&n->pane), err);
    for (size_t i = 0; st == status_ok && i < tell->len; i++) {
        str session = buf_str(&tell->items[i]);
        st = sstore_write_history(db, session, event, err);
        if (st == status_ok) st = sstore_trim_history(db, session, err);
    }
    if (st == status_ok) st = sstore_write_timings(db, times->items, times->len, err);
    if (st != status_ok) {
        sstore_rollback(db);
        return st;
    }
    return sstore_commit(db, err);
}

STATUS static enum status note_locked(struct sstore_store *s, const struct sproto_note *given, bool *changed, struct error *err) {
    struct allocator *a = s->a;
    struct buf key;
    buf_init(&key, alloc_heap());
    sproto_note_key(given, &key);
    struct sstore_row zero = {0};
    const struct sstore_row *r = sstore_row_at(s, buf_str(&key));
    if (r == nullptr) r = &zero;

    struct sproto_note n;
    sstore_copy(&sproto_note_decl, given, &n, a);
    if (n.head.len == 0) {
        set_text(&n.head, buf_str(&r->note.head));
        sstore_list_drop(&sproto_check_decl, &n.checks);
        n.checks = (typeof(n.checks)){0};
        for (size_t i = 0; i < r->note.checks.len; i++) {
            sstore_copy(&sproto_check_decl, &r->note.checks.items[i], DECL_PUSH(n.checks, a), a);
        }
        n.opened = r->note.opened;
        n.merged = r->note.merged;
        set_text(&n.queue, buf_str(&r->note.queue));
        set_text(&n.ahead, buf_str(&r->note.ahead));
        apply_stages(&r->note, &n);
    }
    bool news = r->note.url.len == 0 || !str_eq(buf_str(&r->note.state), buf_str(&n.state)) ||
                !str_eq(buf_str(&r->note.detail), buf_str(&n.detail));
    *changed = news || !str_eq(buf_str(&r->note.title), buf_str(&n.title)) || !checks_equal(&r->note, &n) ||
               !sstore_stages_equal(&r->note, &n) || !str_eq(buf_str(&r->note.queue), buf_str(&n.queue)) ||
               !str_eq(buf_str(&r->note.ahead), buf_str(&n.ahead));
    str session = buf_str(&n.session);
    const struct buf *linked_pane = sstore_pairs_get(&r->links, session);
    bool linked = linked_pane != nullptr;
    bool new_link = session.len > 0 && (!linked || !str_eq(buf_str(linked_pane), buf_str(&n.pane)));

    // As the Go's next row: the note and what landing kept, but neither stale nor the head a
    // problem was found on, which the Go's row literal leaves out.
    struct sstore_row next;
    sstore_row_copy(r, &next, a);
    decl_drop(&sproto_note_decl, &next.note);
    sstore_copy(&sproto_note_decl, &n, &next.note, a);
    next.stale = false;
    buf_clear(&next.problem_head);
    bool finished = r->land && !sstore_row_done(r) && sproto_note_done(&n);
    if (finished) {
        buf_clear(&next.problem);
        sstore_names_drop(&next.told);
    }
    if (session.len == 0 && r->note.url.len > 0) next.note.updated = r->note.updated;
    struct sstore_names tell = {0};
    if (news) {
        for (size_t i = 0; i < r->links.len; i++) {
            sstore_names_add(&tell, buf_str(&r->links.items[i].key));
        }
    }
    if (session.len > 0 && !linked) sstore_names_add(&tell, session);
    buf_clear(&next.note.session);
    buf_clear(&next.note.pane);
    struct sproto_note event;
    sstore_copy(&sproto_note_decl, &next.note, &event, alloc_heap());
    event.updated = n.updated;
    struct sproto_timings times = {0};
    sproto_finished(&event, alloc_heap(), &times);

    enum status st = write_note(s->db, &next, buf_str(&key), &n, new_link, &tell, &event, &times, err);
    if (st == status_ok) {
        for (size_t i = 0; i < times.len; i++) {
            sstore_add_timing(s, &times.items[i]);
        }
        if (new_link) sstore_pairs_set(&next.links, session, buf_str(&n.pane));
        sstore_put_row(s, buf_str(&key), &next);
        for (size_t i = 0; i < tell.len; i++) {
            sstore_remember(s, buf_str(&tell.items[i]), &event);
        }
        if (finished) {
            const struct sstore_row *now = sstore_row_at(s, buf_str(&key));
            st = sstore_write_landing(s, now, err);
            if (st == status_ok) st = sstore_write_delivery(s, now, err);
        }
    } else {
        sstore_row_drop(&next);
    }
    *changed = *changed || new_link;
    sproto_timings_drop(&times);
    decl_drop(&sproto_note_decl, &event);
    sstore_names_drop(&tell);
    decl_drop(&sproto_note_decl, &n);
    buf_drop(&key);
    return st;
}

STATUS enum status sstore_note(struct sstore_store *s, const struct sproto_note *n, bool *changed, struct error *err) {
    *changed = false;
    if (n->url.len == 0) {
        error_set(err, "a PR record needs its URL");
        return status_failed;
    }
    lock(s);
    enum status st = note_locked(s, n, changed, err);
    if (st != status_ok) *changed = false;
    unlock(s);
    return st;
}

static void swap_notes(struct sproto_note *x, struct sproto_note *y) {
    struct sproto_note t = *x;
    *x = *y;
    *y = t;
}

void sstore_conversation(struct sstore_store *s, str id, str session, struct allocator *a,
                         struct sproto_conversation *out) {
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
    i = SSTORE_SEARCH(s->history, session, &found);
    if (found && s->history.items[i].list.len > 0) {
        out->history.some = true;
        struct sstore_notes copied;
        notes_copy(&s->history.items[i].list, &copied, a);
        out->history.value.a = copied.a;
        out->history.value.items = copied.items;
        out->history.value.len = copied.len;
        out->history.value.cap = copied.cap;
    }
    struct sstore_notes prs = {0};
    for (size_t k = 0; k < s->prs.len; k++) {
        const struct sstore_row *r = &s->prs.items[k].row;
        const struct buf *pane = sstore_pairs_get(&r->links, session);
        if (pane == nullptr) continue;
        struct sproto_note *n = DECL_PUSH(prs, a);
        sstore_view(s, r, a, n);
        set_text(&n->session, session);
        set_text(&n->pane, buf_str(pane));
    }
    unlock(s);
    // Newest first, a stable sort as the Rust's sort_by_key.
    for (size_t k = 1; k < prs.len; k++) {
        for (size_t j = k; j > 0 && prs.items[j - 1].updated < prs.items[j].updated; j--) {
            swap_notes(&prs.items[j - 1], &prs.items[j]);
        }
    }
    if (prs.len > 0) {
        out->prs.some = true;
        out->prs.value.a = prs.a;
        out->prs.value.items = prs.items;
        out->prs.value.len = prs.len;
        out->prs.value.cap = prs.cap;
    }
}

bool sstore_pr(struct sstore_store *s, str url, struct allocator *a, struct sproto_note *out) {
    lock(s);
    bool found = false;
    for (size_t i = 0; i < s->prs.len && !found; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (str_eq(buf_str(&r->note.url), url)) {
            sstore_view(s, r, a, out);
            found = true;
        }
    }
    unlock(s);
    return found;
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

STATUS enum status sstore_save(struct sstore_store *s, str id, int64_t version, const str *state, bool *saved,
                               struct error *err) {
    *saved = false;
    lock(s);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->conversations, id, &found);
    int64_t held = found ? s->conversations.items[i].version : 0;
    enum status st = status_ok;
    if (held == version) {
        st = sstore_exec(s->db,
                     "INSERT INTO conversations (id, version, state) VALUES (?, ?, ?)\n"
                     "\t\tON CONFLICT (id) DO UPDATE SET version = excluded.version, state = excluded.state",
                     SSTORE_ARGS(SSTORE_TEXT(id), SSTORE_INT(version + 1), state != nullptr ? SSTORE_BLOB(*state) : SSTORE_NULL), err);
        if (st == status_ok) {
            sstore_put_conv(s, id, version + 1, state != nullptr ? *state : (str){0});
            *saved = true;
        }
    }
    unlock(s);
    return st;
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

STATUS enum status sstore_rewrite(struct sstore_store *s, bool (*change)(void *context, str id, str state, struct buf *out),
                                  void *context, bool *any, struct error *err) {
    *any = false;
    lock(s);
    enum status st = status_ok;
    struct buf next;
    buf_init(&next, alloc_heap());
    for (size_t i = 0; st == status_ok && i < s->conversations.len; i++) {
        struct sstore_conv *c = &s->conversations.items[i];
        buf_clear(&next);
        if (!change(context, buf_str(&c->id), buf_str(&c->state), &next)) continue;
        st = sstore_exec(s->db, "UPDATE conversations SET version = ?, state = ? WHERE id = ?",
                     SSTORE_ARGS(SSTORE_INT(c->version + 1), SSTORE_BLOB(buf_str(&next)), SSTORE_TEXT(buf_str(&c->id))), err);
        if (st != status_ok) break;
        c->version++;
        set_text(&c->state, buf_str(&next));
        *any = true;
    }
    buf_drop(&next);
    unlock(s);
    return st;
}

void sstore_unfinished(struct sstore_store *s, struct allocator *a, struct sstore_open_prs *out) {
    *out = (struct sstore_open_prs){0};
    lock(s);
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (sstore_row_done(r) && !sproto_note_releasing(&r->note)) continue;
        struct sstore_open_pr *e = DECL_PUSH(*out, a);
        sstore_copy(&sproto_note_decl, &r->note, &e->note, a);
        e->stale = r->stale;
        e->land = r->land;
        for (size_t k = 0; k < r->links.len; k++) {
            struct buf *b = DECL_PUSH(e->sessions, a);
            buf_init(b, a);
            buf_put(b, buf_str(&r->links.items[k].key));
        }
    }
    unlock(s);
}

void sstore_open_prs_drop(struct sstore_open_prs *l) {
    for (size_t i = 0; i < l->len; i++) {
        decl_drop(&sproto_note_decl, &l->items[i].note);
        sstore_names_drop(&l->items[i].sessions);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_open_prs){0};
}

STATUS enum status sstore_set_stale(struct sstore_store *s, const struct sproto_note *n, bool stale, struct error *err) {
    struct buf key;
    buf_init(&key, alloc_heap());
    sproto_note_key(n, &key);
    lock(s);
    enum status st = status_ok;
    struct sstore_row *r = sstore_row_at(s, buf_str(&key));
    if (r != nullptr && r->stale != stale) {
        st = sstore_exec(s->db, "UPDATE prs SET stale = ? WHERE key = ?", SSTORE_ARGS(SSTORE_INT(stale ? 1 : 0), SSTORE_TEXT(buf_str(&key))),
                     err);
        if (st == status_ok) r->stale = stale;
    }
    unlock(s);
    buf_drop(&key);
    return st;
}

STATUS enum status sstore_add_timings(struct sstore_store *s, const struct sproto_timing *times, size_t count,
                                      struct error *err) {
    lock(s);
    enum status st = sstore_begin(s->db, err);
    if (st == status_ok) {
        st = sstore_write_timings(s->db, times, count, err);
        if (st == status_ok) {
            st = sstore_commit(s->db, err);
        } else {
            sstore_rollback(s->db);
        }
    }
    if (st == status_ok) {
        for (size_t i = 0; i < count; i++) {
            sstore_add_timing(s, &times[i]);
        }
    }
    unlock(s);
    return st;
}

bool sstore_timed(struct sstore_store *s, str repo) {
    struct buf key;
    buf_init(&key, alloc_heap());
    buf_put(&key, repo);
    buf_put_byte(&key, '\0');
    buf_put(&key, STR(SPROTO_WHOLE_PR));
    lock(s);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->timings, buf_str(&key), &found);
    bool timed = found && s->timings.items[i].list.len >= SSTORE_TIMED_ENOUGH;
    unlock(s);
    buf_drop(&key);
    return timed;
}

int64_t sstore_usual(struct sstore_store *s, str repo, str name) {
    lock(s);
    int64_t usual = sstore_usual_secs(s, repo, name);
    unlock(s);
    return usual;
}

STATUS enum status sstore_set_account(struct sstore_store *s, const struct sproto_account_reading *r, bool *kept,
                                      struct error *err) {
    *kept = false;
    str provider = buf_str(&r->provider);
    lock(s);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->accounts, provider, &found);
    enum status st = status_ok;
    if (!found || s->accounts.items[i].reading.observed < r->observed) {
        // Go's nil reading is NULL, which the column refuses.
        st = sstore_exec(s->db,
                     "INSERT INTO account (provider, observed, reading) VALUES (?, ?, ?)\n"
                     "\t\tON CONFLICT (provider) DO UPDATE SET observed = excluded.observed, reading = "
                     "excluded.reading",
                     SSTORE_ARGS(SSTORE_TEXT(provider), SSTORE_INT(r->observed),
                             r->reading.some ? SSTORE_BLOB(buf_str(&r->reading.value)) : SSTORE_NULL),
                     err);
        if (st == status_ok) {
            if (found) {
                decl_drop(&sproto_account_reading_decl, &s->accounts.items[i].reading);
            } else {
                struct sstore_account_rec *e = SSTORE_INSERT(s->accounts, s->a, i);
                buf_init(&e->provider, s->a);
                buf_put(&e->provider, provider);
            }
            sstore_copy(&sproto_account_reading_decl, r, &s->accounts.items[i].reading, s->a);
            *kept = true;
        }
    }
    unlock(s);
    return st;
}

bool sstore_account(struct sstore_store *s, str provider, struct allocator *a, struct sproto_account_reading *out) {
    lock(s);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->accounts, provider, &found);
    if (found) sstore_copy(&sproto_account_reading_decl, &s->accounts.items[i].reading, out, a);
    unlock(s);
    return found;
}

STATUS enum status sstore_ask(struct sstore_store *s, str session, str text, struct error *err) {
    lock(s);
    enum status st =
        sstore_exec(s->db, "INSERT INTO ask (session, text) VALUES (?, ?)", SSTORE_ARGS(SSTORE_TEXT(session), SSTORE_TEXT(text)), err);
    unlock(s);
    return st;
}

STATUS enum status sstore_set_ci_load(struct sstore_store *s, const struct sproto_ci_load *l, struct error *err) {
    struct buf data;
    buf_init(&data, alloc_heap());
    sstore_marshal(&sproto_ci_load_decl, l, &data);
    lock(s);
    enum status st = sstore_exec(s->db,
                             "INSERT INTO ci_load (id, reading) VALUES (1, ?)\n"
                             "\t\tON CONFLICT (id) DO UPDATE SET reading = excluded.reading",
                             SSTORE_ARGS(SSTORE_BLOB(buf_str(&data))), err);
    if (st == status_ok) {
        if (s->has_ci_load) decl_drop(&sproto_ci_load_decl, &s->ci_load);
        sstore_copy(&sproto_ci_load_decl, l, &s->ci_load, s->a);
        s->has_ci_load = true;
    }
    unlock(s);
    buf_drop(&data);
    return st;
}

bool sstore_ci_load(struct sstore_store *s, struct allocator *a, struct sproto_ci_load *out) {
    lock(s);
    bool has = s->has_ci_load;
    if (has) sstore_copy(&sproto_ci_load_decl, &s->ci_load, out, a);
    unlock(s);
    return has;
}

STATUS enum status sstore_set_cursor(struct sstore_store *s, str topic, const struct sstore_cursor *c, struct error *err) {
    lock(s);
    enum status st = sstore_exec(s->db,
                             "INSERT INTO stream_cursor (topic, id, time) VALUES (?, ?, ?)\n"
                             "\t\tON CONFLICT (topic) DO UPDATE SET id = excluded.id, time = excluded.time",
                             SSTORE_ARGS(SSTORE_TEXT(topic), SSTORE_TEXT(buf_str(&c->id)), SSTORE_INT(c->time)), err);
    unlock(s);
    return st;
}

bool sstore_cursor_of(struct sstore_store *s, str topic, struct allocator *a, struct sstore_cursor *out) {
    lock(s);
    sqlite3_stmt *st = nullptr;
    struct error ignored;
    bool row = false;
    if (sstore_query(s->db, "SELECT id, time FROM stream_cursor WHERE topic = ?", SSTORE_ARGS(SSTORE_TEXT(topic)), &st,
                 &ignored) == status_ok &&
        sstore_step(s->db, st, &row, &ignored) == status_ok && row &&
        sqlite3_column_type(st, 0) != SQLITE_NULL && sqlite3_column_type(st, 1) == SQLITE_INTEGER) {
        *out = (struct sstore_cursor){0};
        buf_init(&out->id, a);
        sstore_column(st, 0, &out->id);
        out->time = sstore_column_int(st, 1);
    } else {
        row = false;
    }
    sqlite3_finalize(st);
    unlock(s);
    return row;
}

STATUS enum status sstore_drop_cursor(struct sstore_store *s, str topic, struct error *err) {
    lock(s);
    enum status st = sstore_exec(s->db, "DELETE FROM stream_cursor WHERE topic = ?", SSTORE_ARGS(SSTORE_TEXT(topic)), err);
    unlock(s);
    return st;
}

STATUS enum status sstore_ticket_records(struct sstore_store *s, struct allocator *a, struct sstore_ticket_records *out,
                                         struct error *err) {
    *out = (struct sstore_ticket_records){0};
    lock(s);
    sqlite3_stmt *st = nullptr;
    enum status rc = sstore_query(s->db, "SELECT key, ticket, text, close, commented FROM ticket_records ORDER BY key",
                              nullptr, 0, &st, err);
    bool row = true;
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct sstore_ticket_record *r = DECL_PUSH(*out, a);
        buf_init(&r->key, a);
        buf_init(&r->ticket, a);
        buf_init(&r->text, a);
        sstore_column(st, 0, &r->key);
        sstore_column(st, 1, &r->ticket);
        sstore_column(st, 2, &r->text);
        r->close = sstore_column_int(st, 3) != 0;
        r->commented = sstore_column_int(st, 4) != 0;
    }
    sqlite3_finalize(st);
    unlock(s);
    if (rc != status_ok) sstore_ticket_records_drop(out);
    return rc;
}

void sstore_ticket_records_drop(struct sstore_ticket_records *l) {
    for (size_t i = 0; i < l->len; i++) {
        buf_drop(&l->items[i].key);
        buf_drop(&l->items[i].ticket);
        buf_drop(&l->items[i].text);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_ticket_records){0};
}

str sstore_ticket_id(const struct sstore_ticket_record *r) {
    // Go's path.Base: the last element, trailing slashes dropped; "." for none, "/" for only slashes.
    str p = buf_str(&r->ticket);
    if (p.len == 0) return STR(".");
    size_t end = p.len;
    while (end > 0 && p.ptr[end - 1] == '/') {
        end--;
    }
    if (end == 0) return STR("/");
    size_t start = end;
    while (start > 0 && p.ptr[start - 1] != '/') {
        start--;
    }
    return str_slice(p, start, end - start);
}

STATUS enum status sstore_ticket_commented(struct sstore_store *s, str key, struct error *err) {
    lock(s);
    enum status st =
        sstore_exec(s->db, "UPDATE ticket_records SET commented = 1 WHERE key = ?", SSTORE_ARGS(SSTORE_TEXT(key)), err);
    unlock(s);
    return st;
}

STATUS enum status sstore_ticket_recorded(struct sstore_store *s, str key, struct error *err) {
    lock(s);
    enum status st = sstore_exec(s->db, "DELETE FROM ticket_records WHERE key = ?", SSTORE_ARGS(SSTORE_TEXT(key)), err);
    unlock(s);
    return st;
}
