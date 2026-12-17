// The records in memory (store.rs): the Go's store.go, land.go, own.go, deliver.go, wait.go,
// timing.go and the smaller record files, one function to one function.
#include "internal.h"

#include <stdio.h>
#include <stdlib.h>

DECL_DESCRIBE(sstore_cursor, SSTORE_CURSOR, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(sstore_approval, SSTORE_APPROVAL, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(sstore_decision, SSTORE_DECISION, .defaulted = true, .null_empty = true);

bool sstore_is(str s, const char *literal) {
    return str_eq(s, str_from(literal));
}

int64_t sstore_now_nanos(void) {
    return platform_unix_ns();
}

void sstore_marshal(const struct decl_type *type, const void *value, struct buf *out) {
    decl_json_write(type, value, decl_json_compact, out);
}

// ---- small sorted lists

void sstore_pairs_drop(struct sstore_pairs *p) {
    for (size_t i = 0; i < p->len; i++) {
        buf_drop(&p->items[i].key);
        buf_drop(&p->items[i].value);
    }
    if (p->cap > 0) ALLOC_DROP(p->a, p->items, p->cap);
    *p = (struct sstore_pairs){0};
}

const struct buf *sstore_pairs_get(const struct sstore_pairs *p, str key) {
    bool found = false;
    size_t i = SSTORE_SEARCH(*p, key, &found);
    return found ? &p->items[i].value : nullptr;
}

void sstore_pairs_set(struct sstore_pairs *p, str key, str value) {
    bool found = false;
    size_t i = SSTORE_SEARCH(*p, key, &found);
    struct allocator *a = p->a != nullptr ? p->a : alloc_heap();
    if (!found) {
        struct sstore_pair *e = SSTORE_INSERT(*p, a, i);
        buf_init(&e->key, a);
        buf_put(&e->key, key);
        buf_init(&e->value, a);
    }
    buf_clear(&p->items[i].value);
    buf_put(&p->items[i].value, value);
}

static void pairs_copy(const struct sstore_pairs *src, struct sstore_pairs *dst, struct allocator *a) {
    *dst = (struct sstore_pairs){0};
    for (size_t i = 0; i < src->len; i++) {
        struct sstore_pair *e = SSTORE_INSERT(*dst, a, i);
        buf_init(&e->key, a);
        buf_put(&e->key, buf_str(&src->items[i].key));
        buf_init(&e->value, a);
        buf_put(&e->value, buf_str(&src->items[i].value));
    }
}

void sstore_pairs_remove(struct sstore_pairs *p, str key) {
    bool found = false;
    size_t i = SSTORE_SEARCH(*p, key, &found);
    if (!found) return;
    buf_drop(&p->items[i].key);
    buf_drop(&p->items[i].value);
    SSTORE_REMOVE(*p, i);
}

void sstore_names_drop(struct sstore_names *l) {
    for (size_t i = 0; i < l->len; i++) {
        buf_drop(&l->items[i]);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_names){0};
}

bool sstore_names_has(const struct sstore_names *n, str name) {
    bool found = false;
    (void)SSTORE_SEARCH(*n, name, &found);
    return found;
}

void sstore_names_add(struct sstore_names *n, str name) {
    bool found = false;
    size_t i = SSTORE_SEARCH(*n, name, &found);
    if (found) return;
    struct allocator *a = n->a != nullptr ? n->a : alloc_heap();
    struct buf *b = SSTORE_INSERT(*n, a, i);
    buf_init(b, a);
    buf_put(b, name);
}

void sstore_names_remove(struct sstore_names *n, str name) {
    bool found = false;
    size_t i = SSTORE_SEARCH(*n, name, &found);
    if (!found) return;
    buf_drop(&n->items[i]);
    SSTORE_REMOVE(*n, i);
}

static void names_copy(const struct sstore_names *src, struct sstore_names *dst, struct allocator *a) {
    *dst = (struct sstore_names){0};
    for (size_t i = 0; i < src->len; i++) {
        sstore_names_add(dst, buf_str(&src->items[i]));
    }
    if (dst->a == nullptr) dst->a = a;
}

void sstore_notes_drop(struct sstore_notes *l) {
    for (size_t i = 0; i < l->len; i++) {
        decl_drop(&sproto_note_decl, &l->items[i]);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_notes){0};
}

// ---- rows

void sstore_row_drop(struct sstore_row *r) {
    decl_drop(&sproto_note_decl, &r->note);
    sstore_pairs_drop(&r->links);
    buf_drop(&r->problem);
    buf_drop(&r->problem_head);
    sstore_names_drop(&r->told);
    buf_drop(&r->owner);
    sstore_pairs_drop(&r->waiters);
    decl_drop(&sproto_delivery_decl, &r->delivery);
}

void sstore_row_copy(const struct sstore_row *src, struct sstore_row *dst, struct allocator *a) {
    *dst = (struct sstore_row){.stale = src->stale, .land = src->land, .handed = src->handed};
    sstore_copy(&sproto_note_decl, &src->note, &dst->note, a);
    pairs_copy(&src->links, &dst->links, a);
    buf_init(&dst->problem, a);
    buf_put(&dst->problem, buf_str(&src->problem));
    buf_init(&dst->problem_head, a);
    buf_put(&dst->problem_head, buf_str(&src->problem_head));
    names_copy(&src->told, &dst->told, a);
    buf_init(&dst->owner, a);
    buf_put(&dst->owner, buf_str(&src->owner));
    pairs_copy(&src->waiters, &dst->waiters, a);
    sstore_copy(&sproto_delivery_decl, &src->delivery, &dst->delivery, a);
}

struct sstore_row *sstore_row_at(struct sstore_store *s, str key) {
    bool found = false;
    size_t i = SSTORE_SEARCH(s->prs, key, &found);
    return found ? &s->prs.items[i].row : nullptr;
}

struct sstore_row *sstore_row_put(struct sstore_store *s, str key) {
    bool found = false;
    size_t i = SSTORE_SEARCH(s->prs, key, &found);
    if (found) return &s->prs.items[i].row;
    struct sstore_keyed_row *e = SSTORE_INSERT(s->prs, s->a, i);
    buf_init(&e->key, s->a);
    buf_put(&e->key, key);
    sstore_copy(&sproto_note_decl, &(struct sproto_note){0}, &e->row.note, s->a);
    buf_init(&e->row.problem, s->a);
    buf_init(&e->row.problem_head, s->a);
    buf_init(&e->row.owner, s->a);
    return &e->row;
}

bool sstore_row_done(const struct sstore_row *r) {
    return sproto_note_done(&r->note);
}

bool sstore_row_delivering(const struct sstore_row *r) {
    return r->land && sstore_is(buf_str(&r->note.state), "merged") && sproto_delivery_open(&r->delivery);
}

bool sstore_row_in_flight(const struct sstore_row *r) {
    return r->land && (!sstore_row_done(r) || sstore_row_delivering(r));
}

static int key_compare(const struct sstore_row *r, const struct sstore_row *o) {
    struct buf a;
    struct buf b;
    buf_init(&a, alloc_heap());
    buf_init(&b, alloc_heap());
    sproto_note_key(&r->note, &a);
    sproto_note_key(&o->note, &b);
    int c = str_compare(buf_str(&a), buf_str(&b));
    buf_drop(&a);
    buf_drop(&b);
    return c;
}

bool sstore_row_before(const struct sstore_row *r, const struct sstore_row *o) {
    return r->handed < o->handed || (r->handed == o->handed && key_compare(r, o) < 0);
}

bool sstore_row_waits(const struct sstore_row *r, str session) {
    return str_eq(buf_str(&r->owner), session) && r->land && r->problem.len == 0 &&
           (!sstore_row_done(r) || sstore_row_delivering(r));
}

bool sstore_row_remote_over(const struct sstore_row *r) {
    str state = buf_str(&r->note.state);
    return sstore_is(state, "closed") || (sstore_is(state, "merged") && r->land && r->delivery.done);
}

bool sstore_row_remote_waits(const struct sstore_row *r, str session) {
    return sstore_pairs_get(&r->waiters, session) != nullptr && !str_eq(buf_str(&r->owner), session) &&
           r->problem.len == 0 && !sstore_row_remote_over(r);
}

bool sstore_stages_equal(const struct sproto_note *x, const struct sproto_note *y) {
    return x->ci_started == y->ci_started && x->ci_finished == y->ci_finished &&
           str_eq(buf_str(&x->merge), buf_str(&y->merge)) && str_eq(buf_str(&x->release), buf_str(&y->release)) &&
           x->release_started == y->release_started && x->released == y->released &&
           str_eq(buf_str(&x->release_run), buf_str(&y->release_run));
}

// ---- timings

static struct sstore_timing_list *timing_list(const struct sstore_store *s, str repo, str name, struct buf *key) {
    buf_put(key, repo);
    buf_put_byte(key, '\0');
    buf_put(key, name);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->timings, buf_str(key), &found);
    return found ? &s->timings.items[i] : nullptr;
}

void sstore_add_timing(struct sstore_store *s, const struct sproto_timing *t) {
    struct buf key;
    buf_init(&key, alloc_heap());
    struct sstore_timing_list *l = timing_list(s, buf_str(&t->repo), buf_str(&t->name), &key);
    if (l == nullptr) {
        bool found = false;
        size_t i = SSTORE_SEARCH(s->timings, buf_str(&key), &found);
        l = SSTORE_INSERT(s->timings, s->a, i);
        buf_init(&l->key, s->a);
        buf_put(&l->key, buf_str(&key));
        l->list = (struct sproto_timings){.a = s->a};
    }
    buf_drop(&key);
    for (size_t i = 0; i < l->list.len; i++) {
        if (str_eq(buf_str(&l->list.items[i].source), buf_str(&t->source))) return;
    }
    // Newest first, as a stable sort by at, descending, keeps them; then only the kept ones.
    size_t at = 0;
    while (at < l->list.len && l->list.items[at].at >= t->at) {
        at++;
    }
    if (at >= SSTORE_TIMINGS_KEPT) return;
    struct sproto_timing *e = SSTORE_INSERT(l->list, s->a, at);
    sstore_copy(&sproto_timing_decl, t, e, s->a);
    while (l->list.len > SSTORE_TIMINGS_KEPT) {
        decl_drop(&sproto_timing_decl, &l->list.items[l->list.len - 1]);
        l->list.len--;
    }
}

static int compare_i64(const void *x, const void *y) {
    int64_t a = *(const int64_t *)x;
    int64_t b = *(const int64_t *)y;
    return (a > b) - (a < b);
}

int64_t sstore_usual_secs(const struct sstore_store *s, str repo, str name) {
    struct buf key;
    buf_init(&key, alloc_heap());
    const struct sstore_timing_list *l = timing_list(s, repo, name, &key);
    buf_drop(&key);
    if (l == nullptr || l->list.len == 0) return 0;
    int64_t seconds[SSTORE_TIMINGS_KEPT];
    size_t n = l->list.len;
    for (size_t i = 0; i < n; i++) {
        seconds[i] = l->list.items[i].seconds;
    }
    qsort(seconds, n, sizeof seconds[0], compare_i64);
    return seconds[n / 2];
}

static int64_t usual_seconds(void *context, str repo, str stage) {
    return sstore_usual_secs(context, repo, stage);
}

struct sproto_usual sstore_usual_of(const struct sstore_store *s) {
    return (struct sproto_usual){.seconds = usual_seconds, .context = (void *)s};
}

// ---- what a strip shows

void sstore_noted(const struct sstore_store *s, const struct sstore_row *r, struct allocator *a, struct sproto_note *n) {
    sstore_copy(&sproto_note_decl, &r->note, n, a);
    struct sproto_usual usual = sstore_usual_of(s);
    str repo = buf_str(&r->note.repo);
    n->usual = sstore_usual_secs(s, repo, STR(SPROTO_WHOLE_PR));
    n->usual_ci = sstore_usual_secs(s, repo, STR(SPROTO_STAGE_CI));
    n->usual_release = sstore_usual_secs(s, repo, STR(SPROTO_STAGE_RELEASE));
    n->usual_total = sstore_usual_secs(s, repo, STR(SPROTO_STAGE_TOTAL));
    if (sstore_row_delivering(r)) {
        buf_clear(&n->delivery);
        sproto_delivery_doing(&r->delivery, usual, &n->delivery);
        buf_clear(&n->delivery_stage);
        buf_put(&n->delivery_stage, sproto_delivery_stage(&r->delivery));
        struct sproto_now now;
        sproto_delivery_now(&r->delivery, usual, a, &now);
        buf_clear(&n->delivery_step);
        buf_put(&n->delivery_step, now.step);
        buf_clear(&n->delivery_subject);
        buf_put(&n->delivery_subject, buf_str(&now.subject));
        n->delivery_usual = now.usual;
        n->delivery_late = now.late;
        buf_drop(&now.subject);
    }
    n->delivered = r->land && sstore_is(buf_str(&r->note.state), "merged") && r->delivery.done;
    if (r->land) {
        buf_clear(&n->problem);
        buf_put(&n->problem, buf_str(&r->problem));
    }
    for (size_t i = 0; i < n->checks.len; i++) {
        n->checks.items[i].usual = sstore_usual_secs(s, repo, buf_str(&n->checks.items[i].name));
    }
}

// The steps the PR has still to go through (ATC-223), into n's to_come.
static void to_come(const struct sstore_store *s, const struct sstore_row *r, struct sproto_note *n, struct allocator *a) {
    if (n->delivered || sstore_is(buf_str(&n->state), "closed")) return;
    const struct sstore_row *last = nullptr;
    bool commit = sproto_note_commit(&r->note);
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *p = &s->prs.items[i].row;
        if (p == r || !str_eq(buf_str(&p->note.host), buf_str(&r->note.host)) ||
            !str_eq(buf_str(&p->note.repo), buf_str(&r->note.repo)) || sproto_note_commit(&p->note) != commit ||
            !p->land || !sstore_is(buf_str(&p->note.state), "merged") || !p->delivery.done) {
            continue;
        }
        if (last == nullptr || p->note.merged > last->note.merged) last = p;
    }
    if (last == nullptr) return;
    struct sproto_note noted;
    sstore_noted(s, last, a, &noted);
    struct sproto_steps_to_come steps = {.a = a};
    sproto_steps_to_come(n, &r->delivery, &noted, &last->delivery, sstore_usual_of(s), a, &steps);
    decl_drop(&sproto_note_decl, &noted);
    // n's list is empty here (a view's note has no steps), so it takes the list whole.
    sstore_list_drop(&sproto_step_to_come_decl, &n->to_come);
    n->to_come.a = steps.len > 0 ? steps.a : nullptr;
    n->to_come.items = steps.items;
    n->to_come.len = steps.len;
    n->to_come.cap = steps.cap;
}

void sstore_view(const struct sstore_store *s, const struct sstore_row *r, struct allocator *a, struct sproto_note *out) {
    sstore_noted(s, r, a, out);
    to_come(s, r, out, a);
}

void sstore_remember(struct sstore_store *s, str session, const struct sproto_note *n) {
    bool found = false;
    size_t i = SSTORE_SEARCH(s->history, session, &found);
    if (!found) {
        struct sstore_history *h = SSTORE_INSERT(s->history, s->a, i);
        buf_init(&h->session, s->a);
        buf_put(&h->session, session);
    }
    struct sstore_notes *list = &s->history.items[i].list;
    struct sproto_note *e = DECL_PUSH(*list, s->a);
    // What the history shows of it, and no more.
    const struct sproto_note shown = {.updated = n->updated, .state = n->state, .detail = n->detail,
                                      .repo = n->repo, .number = n->number, .url = n->url};
    sstore_copy(&sproto_note_decl, &shown, e, s->a);
    buf_put(&e->session, session);
    if (list->len > SSTORE_HISTORY_KEPT) {
        size_t cut = list->len - SSTORE_HISTORY_KEPT;
        for (size_t k = 0; k < cut; k++) {
            decl_drop(&sproto_note_decl, &list->items[0]);
            SSTORE_REMOVE(*list, 0);
        }
    }
}

// ---- landing's records

void sstore_mark(struct sstore_store *s, str key) {
    struct sstore_row *r = sstore_row_at(s, key);
    if (r == nullptr || r->land) return;
    r->land = true;
    r->handed = sstore_now_nanos();
    sstore_moved(s);
}

bool sstore_claim(struct sstore_store *s, str key, str session) {
    struct sstore_row *r = sstore_row_at(s, key);
    if (r == nullptr || session.len == 0 || r->owner.len > 0) return false;
    buf_put(&r->owner, session);
    sstore_moved(s);
    return true;
}

void sstore_set_continue(struct sstore_store *s, str key, bool on) {
    if (on) {
        sstore_names_add(&s->continues, key);
    } else {
        sstore_names_remove(&s->continues, key);
    }
    sstore_moved(s);
}


bool sstore_owns_in_flight(const struct sstore_store *s, str session) {
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (str_eq(buf_str(&r->owner), session) && sstore_row_in_flight(r)) return true;
    }
    return false;
}

void sstore_finished(const struct sstore_store *s, const struct sstore_row *r, struct buf *out) {
    if (!sstore_is(buf_str(&r->note.state), "merged")) {
        struct sproto_notice n;
        sproto_notice_new(&n, alloc_heap(), STR("Closed without landing"), buf_str(&r->note.title),
                          buf_str(&r->note.url));
        sproto_notice_text(&n, STR("state"), buf_str(&r->note.state));
        sproto_notice_write(&n, out);
        sproto_notice_drop(&n);
        return;
    }
    struct sproto_clock now = {.now = platform_unix_ns() / 1000000000};
    sproto_delivery_post(&r->delivery, &r->note, sstore_usual_of(s), now, out);
}

void sstore_add_ticket_record(struct sstore_store *s, const struct sstore_row *r, bool keep_open) {
    struct buf key, post;
    buf_init(&key, alloc_heap());
    buf_init(&post, alloc_heap());
    sproto_note_key(&r->note, &key);
    sstore_finished(s, r, &post);
    bool found = false;
    size_t i = SSTORE_SEARCH(s->tickets, buf_str(&key), &found);
    struct sstore_ticket_record *t = found ? &s->tickets.items[i] : SSTORE_INSERT(s->tickets, s->a, i);
    if (!found) {
        buf_init(&t->key, s->a);
        buf_put(&t->key, buf_str(&key));
        buf_init(&t->ticket, s->a);
        buf_init(&t->text, s->a);
    }
    buf_clear(&t->ticket);
    buf_put(&t->ticket, buf_str(&r->delivery.ticket));
    buf_clear(&t->text);
    sstore_ticket_text(buf_str(&post), &t->text);
    t->close = !keep_open;
    t->commented = false;
    buf_drop(&key);
    buf_drop(&post);
}

int64_t sstore_asks(const struct sstore_store *s, str session, struct buf *text) {
    int64_t last = 0;
    for (size_t i = 0; i < s->asks.len; i++) {
        const struct sstore_ask_rec *a = &s->asks.items[i];
        if (!str_eq(buf_str(&a->session), session)) continue;
        if (last != 0) buf_put(text, STR("\n\n"));
        last = a->id;
        buf_put(text, buf_str(&a->text));
    }
    return last;
}

static bool trim_space(char c) {
    return c == ' ' || c == '\n' || c == '\t' || c == '\r' || c == '\f' || c == '\v';
}

void sstore_ticket_text(str post, struct buf *out) {
    struct buf kept;
    buf_init(&kept, alloc_heap());
    str rest = post;
    while (rest.len > 0) {
        // rest is at a line's start here.
        size_t line_end = str_find(rest, STR("\n"));
        str line = str_slice(rest, 0, line_end);
        size_t end = 0; // past the line's last "-->" after its opening "<!--", 0 for no comment
        if (str_starts_with(line, STR("<!--"))) {
            for (size_t i = line.len; i >= 7; i--) {
                if (str_eq(str_slice(line, i - 3, 3), STR("-->"))) {
                    end = i;
                    break;
                }
            }
        }
        if (end > 0) {
            str after = str_slice(rest, end, rest.len);
            if (str_starts_with(after, STR("\n"))) {
                rest = str_slice(after, 1, after.len);
                continue;
            }
            // What follows the comment on its line stays; the next match can only begin at the
            // next line.
            size_t nl = str_find(after, STR("\n"));
            size_t tail = nl == after.len ? after.len : nl + 1;
            buf_put(&kept, str_slice(after, 0, tail));
            rest = str_slice(after, tail, after.len);
            continue;
        }
        size_t take = line_end + 1 < rest.len ? line_end + 1 : rest.len;
        buf_put(&kept, str_slice(rest, 0, take));
        rest = str_slice(rest, take, rest.len);
    }
    // Rust's str::trim, which ASCII white space covers in what claude-harness posts.
    str t = buf_str(&kept);
    size_t start = 0;
    size_t stop = t.len;
    while (start < stop && trim_space(t.ptr[start])) {
        start++;
    }
    while (stop > start && trim_space(t.ptr[stop - 1])) {
        stop--;
    }
    buf_put(out, str_slice(t, start, stop - start));
    buf_drop(&kept);
}

void sstore_approval_key(const struct sstore_approval *a, struct buf *out) {
    buf_put(out, STR("approval "));
    buf_put(out, buf_str(&a->kind));
    buf_put(out, STR(" "));
    buf_put(out, buf_str(&a->id));
}

bool sstore_decided(const struct sstore_decision *d) {
    return d->status.len > 0 && !sstore_is(buf_str(&d->status), "pending");
}

void sstore_approval_rec_drop(struct sstore_approval_rec *r) {
    buf_drop(&r->key);
    decl_drop(&sstore_approval_decl, &r->a);
    buf_drop(&r->session);
    decl_drop(&sstore_decision_decl, &r->decision);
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
    s->runs_from = INT64_MAX;
    platform_mutex_init(&s->lock);
    return s;
}

void sstore_free(struct sstore_store *s) {
    if (s == nullptr) return;
    for (size_t i = 0; i < s->prs.len; i++) {
        buf_drop(&s->prs.items[i].key);
        sstore_row_drop(&s->prs.items[i].row);
    }
    if (s->prs.cap > 0) ALLOC_DROP(s->prs.a, s->prs.items, s->prs.cap);
    for (size_t i = 0; i < s->history.len; i++) {
        buf_drop(&s->history.items[i].session);
        sstore_notes_drop(&s->history.items[i].list);
    }
    if (s->history.cap > 0) ALLOC_DROP(s->history.a, s->history.items, s->history.cap);
    for (size_t i = 0; i < s->conversations.len; i++) {
        buf_drop(&s->conversations.items[i].id);
        buf_drop(&s->conversations.items[i].state);
    }
    if (s->conversations.cap > 0) ALLOC_DROP(s->conversations.a, s->conversations.items, s->conversations.cap);
    sstore_names_drop(&s->continues);
    for (size_t i = 0; i < s->timings.len; i++) {
        buf_drop(&s->timings.items[i].key);
        sproto_timings_drop(&s->timings.items[i].list);
    }
    if (s->timings.cap > 0) ALLOC_DROP(s->timings.a, s->timings.items, s->timings.cap);
    for (size_t i = 0; i < s->accounts.len; i++) {
        buf_drop(&s->accounts.items[i].provider);
        decl_drop(&sproto_account_reading_decl, &s->accounts.items[i].reading);
    }
    if (s->accounts.cap > 0) ALLOC_DROP(s->accounts.a, s->accounts.items, s->accounts.cap);
    if (s->has_ci_load) decl_drop(&sproto_ci_load_decl, &s->ci_load);
    for (size_t i = 0; i < s->approvals.len; i++) {
        sstore_approval_rec_drop(&s->approvals.items[i]);
    }
    if (s->approvals.cap > 0) ALLOC_DROP(s->approvals.a, s->approvals.items, s->approvals.cap);
    for (size_t i = 0; i < s->asks.len; i++) sstore_ask_drop(&s->asks.items[i]);
    if (s->asks.cap > 0) ALLOC_DROP(s->asks.a, s->asks.items, s->asks.cap);
    for (size_t i = 0; i < s->runs.len; i++) decl_drop(&sstore_run_decl, &s->runs.items[i]);
    if (s->runs.cap > 0) ALLOC_DROP(s->runs.a, s->runs.items, s->runs.cap);
    struct sstore_ticket_records tickets = {s->tickets.a, s->tickets.items, s->tickets.len, s->tickets.cap};
    sstore_ticket_records_drop(&tickets);
    if (s->has_cursor) decl_drop(&sstore_cursor_decl, &s->cursor);
    platform_mutex_finish(&s->lock);
    struct allocator *a = s->a;
    ALLOC_DROP(a, s, 1);
}
