// The store's methods from the landing on, as the Go's exported ones (api.rs's second half): who
// owns a PR and hears of it, what stops it, what a session hasn't heard, deliveries, remote waits,
// approvals, runs and the held post.
#include "internal.h"

DECL_DESCRIBE(sstore_run, SSTORE_RUN, .defaulted = true, .null_empty = true);

// How long runs are kept: a day.
#define RUNS_KEPT ((int64_t)24 * 3600)

static void hold(struct sstore_store *s) {
    platform_mutex_lock(&s->lock);
}

static void release(struct sstore_store *s) {
    platform_mutex_unlock(&s->lock);
}

static void put_text(struct buf *b, str s) {
    if (b->a == nullptr) buf_init(b, alloc_heap());
    buf_clear(b);
    buf_put(b, s);
}

static struct buf text_of(struct allocator *a, str s) {
    struct buf b;
    buf_init(&b, a);
    buf_put(&b, s);
    return b;
}

// Now, in this PC's zone, as the Rust's now_local had it.
static struct sproto_clock now_local(void) {
    return (struct sproto_clock){.now = platform_unix_ns() / 1000000000};
}

// The row n names, its key into key (which the caller drops); nullptr for none.
static struct sstore_row *row_of(struct sstore_store *s, const struct sproto_note *n, struct buf *key) {
    buf_init(key, alloc_heap());
    sproto_note_key(n, key);
    return sstore_row_at(s, buf_str(key));
}

static bool is_owner(const struct sstore_row *r, str session) {
    return str_eq(buf_str(&r->owner), session);
}

static bool state_is(const struct sstore_row *r, const char *state) {
    return sstore_is(buf_str(&r->note.state), state);
}

// Go's path.Base: the last element, trailing slashes dropped; "." for none, "/" for only slashes.
str sstore_path_base(str p) {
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

void sstore_in_flight(struct sstore_store *s, struct allocator *a, struct sstore_notes *out) {
    *out = (struct sstore_notes){0};
    hold(s);
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (sstore_row_in_flight(r)) sstore_copy(&sproto_note_decl, &r->note, DECL_PUSH(*out, a), a);
    }
    release(s);
}

STATUS enum status sstore_own(struct sstore_store *s, const struct sproto_note *n, str session, struct error *err) {
    struct buf key;
    hold(s);
    enum status st = status_ok;
    if (row_of(s, n, &key) == nullptr) {
        error_set(err, "%.*s isn't recorded", (int)key.len, key.ptr);
        st = status_failed;
    } else {
        (void)sstore_claim(s, buf_str(&key), session);
    }
    release(s);
    buf_drop(&key);
    return st;
}

void sstore_owner(struct sstore_store *s, const struct sproto_note *n, struct buf *out) {
    struct buf key;
    hold(s);
    const struct sstore_row *r = row_of(s, n, &key);
    if (r != nullptr) buf_put(out, buf_str(&r->owner));
    release(s);
    buf_drop(&key);
}

STATUS static enum status give_locked(struct sstore_store *s, str key, struct sstore_row *r, str from, str to,
                                      struct error *err) {
    if (r == nullptr) {
        error_set(err, "%.*s isn't recorded here", (int)key.len, key.ptr);
        return status_failed;
    }
    if (r->owner.len == 0) {
        error_set(err, "nobody owns %.*s: the next session to hand it over will", (int)key.len, key.ptr);
        return status_failed;
    }
    if (!is_owner(r, from)) {
        error_set(err, "session %.*s owns %.*s, and only it can give it up", (int)r->owner.len, r->owner.ptr,
                  (int)key.len, key.ptr);
        return status_failed;
    }
    bool linked = sstore_pairs_get(&r->links, to) != nullptr;
    put_text(&r->owner, to);
    if (to.len > 0 && !linked) sstore_pairs_set(&r->links, to, STR(""));
    // A continue on it was the giver's choice, not the new owner's (SES-465).
    sstore_set_continue(s, key, false);
    return status_ok;
}

STATUS enum status sstore_give(struct sstore_store *s, const struct sproto_note *n, str from, str to,
                               struct error *err) {
    struct buf key;
    hold(s);
    struct sstore_row *r = row_of(s, n, &key);
    enum status st = give_locked(s, buf_str(&key), r, from, to, err);
    release(s);
    buf_drop(&key);
    return st;
}

STATUS enum status sstore_choose_continue(struct sstore_store *s, str session, const struct sproto_note *n,
                                          struct buf *said, struct error *err) {
    struct buf key;
    hold(s);
    const struct sstore_row *r = row_of(s, n, &key);
    enum status st = status_failed;
    if (r == nullptr || !r->land) {
        error_set(err, "strip-owner isn't landing that PR: continue names a PR this session handed over, once it "
                       "is open");
    } else if (!is_owner(r, session)) {
        error_set(err, "that PR isn't this session's: continue names a PR this session handed over");
    } else if (!sstore_row_in_flight(r)) {
        error_set(err, "that PR has finished: its release record is on its work package");
    } else {
        sstore_set_continue(s, buf_str(&key), true);
        st = status_ok;
    }
    release(s);
    buf_drop(&key);
    if (st == status_ok) buf_put(said, STR(SSTORE_CONTINUE_LINE));
    return st;
}

bool sstore_continues(struct sstore_store *s, const struct sproto_note *n) {
    struct buf key;
    buf_init(&key, alloc_heap());
    sproto_note_key(n, &key);
    hold(s);
    bool on = sstore_names_has(&s->continues, buf_str(&key));
    release(s);
    buf_drop(&key);
    return on;
}

// The PR is merged, handed over and delivered without waking its owner.
static bool delivered_quietly(const struct sstore_row *r) {
    return r->owner.len > 0 && r->land && state_is(r, "merged") && r->delivery.done && r->delivery.quiet;
}

void sstore_alert_for(struct sstore_store *s, const struct sproto_note *n, struct buf *out) {
    struct buf key;
    hold(s);
    const struct sstore_row *r = row_of(s, n, &key);
    if (r != nullptr && delivered_quietly(r) && !sstore_owns_in_flight(s, buf_str(&r->owner))) {
        buf_put(out, buf_str(&r->owner));
    }
    release(s);
    buf_drop(&key);
}

void sstore_show_for(struct sstore_store *s, const struct sproto_note *n, struct buf *session, struct buf *record) {
    struct buf key;
    hold(s);
    const struct sstore_row *r = row_of(s, n, &key);
    if (r != nullptr && delivered_quietly(r)) {
        buf_put(session, buf_str(&r->owner));
        sstore_finished(s, r, record);
    }
    release(s);
    buf_drop(&key);
}

void sstore_hand(struct sstore_store *s, const struct sproto_note *n) {
    struct buf key;
    hold(s);
    if (row_of(s, n, &key) != nullptr) {
        (void)sstore_claim(s, buf_str(&key), buf_str(&n->session));
        sstore_mark(s, buf_str(&key));
    }
    release(s);
    buf_drop(&key);
}

// Landing, unfinished and with nothing stopping it.
static bool clear_to_land(const struct sstore_row *r) {
    return r->land && !sstore_row_done(r) && r->problem.len == 0;
}

bool sstore_front(struct sstore_store *s, const struct sproto_note *n) {
    struct buf key;
    hold(s);
    const struct sstore_row *me = row_of(s, n, &key);
    bool front = me != nullptr && clear_to_land(me);
    for (size_t i = 0; front && i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (r != me && clear_to_land(r) && str_eq(buf_str(&r->note.host), buf_str(&me->note.host)) &&
            str_eq(buf_str(&r->note.repo), buf_str(&me->note.repo)) && sstore_row_before(r, me)) {
            front = false;
        }
    }
    release(s);
    buf_drop(&key);
    return front;
}

bool sstore_landing(struct sstore_store *s, const struct sproto_note *n) {
    struct buf key;
    hold(s);
    const struct sstore_row *r = row_of(s, n, &key);
    bool landing = r != nullptr && r->land && !sstore_row_done(r);
    release(s);
    buf_drop(&key);
    return landing;
}

bool sstore_trouble(struct sstore_store *s, const struct sproto_note *n, str problem, str head) {
    if (problem.len == 0) head = (str){0};
    struct buf key;
    hold(s);
    struct sstore_row *r = row_of(s, n, &key);
    bool changed = false;
    if (r != nullptr && r->land &&
        !(str_eq(buf_str(&r->problem), problem) && str_eq(buf_str(&r->problem_head), head))) {
        changed = !str_eq(buf_str(&r->problem), problem);
        put_text(&r->problem, problem);
        put_text(&r->problem_head, head);
        if (changed) sstore_names_drop(&r->told);
        sstore_moved(s);
    }
    release(s);
    buf_drop(&key);
    return changed;
}

void sstore_problem(struct sstore_store *s, const struct sproto_note *n, struct buf *out) {
    struct buf key;
    hold(s);
    const struct sstore_row *r = row_of(s, n, &key);
    if (r != nullptr && r->land) buf_put(out, buf_str(&r->problem));
    release(s);
    buf_drop(&key);
}

bool sstore_quiet(struct sstore_store *s, str key) {
    hold(s);
    const struct sstore_row *r = sstore_row_at(s, key);
    bool quiet = r == nullptr || !r->land || (r->problem.len == 0 && !state_is(r, "closed"));
    release(s);
    return quiet;
}

void sstore_problems(struct sstore_store *s, str session, struct allocator *a, struct sstore_problems *out) {
    *out = (struct sstore_problems){0};
    hold(s);
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (!is_owner(r, session) || !r->land || sstore_row_done(r) || r->problem.len == 0 ||
            r->problem_head.len == 0) {
            continue;
        }
        struct sstore_problem *p = DECL_PUSH(*out, a);
        sstore_copy(&sproto_note_decl, &r->note, &p->note, a);
        p->head = text_of(a, buf_str(&r->problem_head));
    }
    release(s);
}

void sstore_problems_drop(struct sstore_problems *l) {
    for (size_t i = 0; i < l->len; i++) {
        decl_drop(&sproto_note_decl, &l->items[i].note);
        buf_drop(&l->items[i].head);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_problems){0};
}

bool sstore_moot(struct sstore_store *s, const struct sproto_note *n, str head) {
    struct buf key;
    hold(s);
    struct sstore_row *r = row_of(s, n, &key);
    bool cleared = r != nullptr && r->land && !sstore_row_done(r) && r->problem.len > 0 && r->problem_head.len > 0 &&
                   !str_eq(buf_str(&r->problem_head), head);
    if (cleared) {
        buf_clear(&r->problem);
        buf_clear(&r->problem_head);
        sstore_names_drop(&r->told);
        sstore_moved(s);
    }
    release(s);
    buf_drop(&key);
    return cleared;
}

// ---- what a session hasn't heard

void sstore_tell_drop(struct sstore_tell *t) {
    buf_drop(&t->session);
    buf_drop(&t->text);
    buf_drop(&t->key);
    buf_drop(&t->problem);
    sstore_names_drop(&t->landed);
    *t = (struct sstore_tell){0};
}

static void tell_init(struct sstore_tell *t, struct allocator *a, str session) {
    *t = (struct sstore_tell){0};
    t->session = text_of(a, session);
    buf_init(&t->text, a);
    buf_init(&t->key, a);
    buf_init(&t->problem, a);
}

static void row_key(const struct sstore_row *r, struct buf *out) {
    sproto_note_key(&r->note, out);
}

static void notice_owner(struct sproto_notice *x, const struct sstore_row *r) {
    if (r->owner.len == 0) return;
    struct buf v;
    buf_init(&v, alloc_heap());
    buf_put(&v, STR("session "));
    sproto_code(buf_str(&r->owner), &v);
    sproto_notice_row(x, STR("owner"), buf_str(&v));
    buf_drop(&v);
}

// A remote wait's notice: head, about the PR, naming its owner.
static void remote_notice(struct sproto_notice *x, const struct sstore_row *r, const char *head_start,
                          const char *head_end) {
    struct buf head;
    buf_init(&head, alloc_heap());
    buf_put(&head, str_from(head_start));
    sproto_head_title(&r->note, &head);
    buf_put(&head, str_from(head_end));
    sproto_notice_new(x, alloc_heap(), buf_str(&head), buf_str(&r->note.title), buf_str(&r->note.url));
    buf_drop(&head);
    notice_owner(x, r);
}

static void remote_finished(const struct sstore_row *r, struct buf *out) {
    struct sproto_notice x;
    if (!state_is(r, "merged")) {
        remote_notice(&x, r, "Remote wait over: ", " closed without landing");
        sproto_notice_text(&x, STR("state"), buf_str(&r->note.state));
    } else {
        remote_notice(&x, r, "Remote wait over: ", " is live");
        struct sproto_rows carried = {0};
        sproto_delivery_carried(&r->delivery, &r->note, alloc_heap(), &carried);
        for (size_t i = 0; i < carried.len; i++) {
            sproto_notice_row(&x, buf_str(&carried.items[i].key), buf_str(&carried.items[i].value));
        }
        sproto_rows_drop(&carried);
    }
    sproto_notice_write(&x, out);
    sproto_notice_drop(&x);
}

static bool ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

// A problem's first line, its bold heading unwrapped.
static str problem_heading(str problem) {
    size_t start = 0;
    size_t end = problem.len;
    while (start < end && ascii_space(problem.ptr[start])) {
        start++;
    }
    while (end > start && ascii_space(problem.ptr[end - 1])) {
        end--;
    }
    str line = str_slice(problem, start, end - start);
    line = str_slice(line, 0, str_find(line, STR("\n")));
    if (str_starts_with(line, STR("**"))) {
        str h = str_slice(line, 2, line.len - 2);
        if (str_ends_with(h, STR("**"))) return str_slice(h, 0, h.len - 2);
    }
    return line;
}

static void remote_stalled(const struct sstore_row *r, struct buf *out) {
    struct sproto_notice x;
    remote_notice(&x, r, "Remote wait stalled: ", "");
    sproto_notice_text(&x, STR("stalled on"), problem_heading(buf_str(&r->problem)));
    sproto_notice_row(&x, STR("waiting for"),
                      r->owner.len == 0 ? STR("a session to hand it over and fix it") : STR("its owner's fix"));
    sproto_notice_write(&x, out);
    sproto_notice_drop(&x);
}

static bool remote_next(const struct sstore_store *s, str session, struct allocator *a, struct sstore_tell *t) {
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        const struct buf *heard = sstore_pairs_get(&r->waiters, session);
        if (heard == nullptr || is_owner(r, session)) continue;
        bool done = sstore_row_remote_over(r);
        bool stalled = !done && r->land && r->problem.len > 0 && !str_eq(buf_str(heard), buf_str(&r->problem));
        if (!done && !stalled) continue;
        tell_init(t, a, session);
        row_key(r, &t->key);
        buf_put(&t->problem, buf_str(&r->problem));
        t->done = done;
        t->remote = true;
        if (done) {
            remote_finished(r, &t->text);
        } else {
            remote_stalled(r, &t->text);
        }
        return true;
    }
    return false;
}

static bool remote_told(struct sstore_store *s, const struct sstore_tell *t) {
    str session = buf_str(&t->session);
    struct sstore_row *r = sstore_row_at(s, buf_str(&t->key));
    if (r == nullptr) return false;
    const struct buf *heard = sstore_pairs_get(&r->waiters, session);
    if (heard == nullptr) return false;
    if (!str_eq(buf_str(&r->problem), buf_str(&t->problem)) || sstore_row_remote_over(r) != t->done ||
        (!t->done && str_eq(buf_str(heard), buf_str(&t->problem)))) {
        return false;
    }
    if (t->done) {
        sstore_pairs_remove(&r->waiters, session);
    } else {
        sstore_pairs_set(&r->waiters, session, buf_str(&t->problem));
    }
    sstore_moved(s);
    return true;
}

// ---- approvals' words

static bool pending(const struct sstore_approval_rec *a) {
    return !sstore_decided(&a->decision);
}

// The grant in words: a scoped grant's scope first and alone ("ssh upstairspc", ATC-293),
// "Break-glass" for one with none, or "Azure access".
static str approval_what(const struct sstore_approval *a) {
    str kind = buf_str(&a->kind);
    if (sstore_is(kind, SPROTO_APPROVAL_BREAK_GLASS) && a->scope.len > 0) return buf_str(&a->scope);
    if (sstore_is(kind, SPROTO_APPROVAL_AZURE)) return STR("Azure access");
    return STR("Break-glass");
}

static void approval_link(const struct sstore_approval *a, struct buf *out) {
    struct buf name;
    buf_init(&name, alloc_heap());
    buf_put(&name, approval_what(a));
    if (a->minutes > 0) buf_format(&name, " for %lld minutes", (long long)a->minutes);
    sproto_link(buf_str(&name), buf_str(&a->approve_url), out);
    buf_drop(&name);
}

static void approval_post(const struct sstore_approval *a, struct sproto_clock now, struct buf *out) {
    struct buf v;
    buf_init(&v, alloc_heap());
    buf_put(&v, approval_what(a));
    buf_put(&v, STR(" requested"));
    struct sproto_notice x;
    sproto_notice_init(&x, alloc_heap(), buf_str(&v));
    sproto_notice_text(&x, STR("reason"), buf_str(&a->reason));
    buf_clear(&v);
    approval_link(a, &v);
    sproto_notice_row(&x, STR("request"), buf_str(&v));
    if (a->request_expires_at > 0) {
        buf_clear(&v);
        sproto_clock_at(a->request_expires_at, now, &v);
        sproto_notice_row(&x, STR("lapses at"), buf_str(&v));
    }
    sproto_notice_row(&x, STR("waiting for"), STR("Nelson to approve or deny it"));
    sproto_notice_write(&x, out);
    sproto_notice_drop(&x);
    buf_drop(&v);
}

// The one line a session hears of its request's decision.
void sstore_grant_outcome(const struct sstore_approval_rec *a, struct sproto_clock now, struct buf *out) {
    str what = approval_what(&a->a);
    const struct sstore_decision *d = &a->decision;
    struct buf by;
    buf_init(&by, alloc_heap());
    if (d->decided_by.len > 0) {
        buf_put(&by, STR(" by "));
        buf_put(&by, buf_str(&d->decided_by));
    }
    str status = buf_str(&d->status);
    buf_put(out, what);
    if (sstore_is(status, SSTORE_APPROVAL_APPROVED)) {
        buf_put(out, STR(" approved"));
        buf_put(out, buf_str(&by));
        if (d->grant_expires_at > 0) {
            buf_put(out, STR(" until "));
            sproto_clock_at(d->grant_expires_at, now, out);
        }
        if (sstore_is(buf_str(&a->a.kind), SPROTO_APPROVAL_AZURE)) {
            buf_put(out, STR(": run `romaine-auth azure login` to sign the Azure CLI in."));
        } else if (a->a.scope.len > 0) {
            buf_put(out, STR(": owner-guard lets this session's calls within it past while it lasts."));
        } else {
            buf_put(out, STR(": owner-guard lets this session past while it lasts."));
        }
    } else if (sstore_is(status, SSTORE_APPROVAL_DENIED)) {
        buf_put(out, STR(" request denied"));
        buf_put(out, buf_str(&by));
        buf_put(out, STR("."));
    } else if (sstore_is(status, SSTORE_APPROVAL_GONE)) {
        buf_put(out, STR(" request "));
        buf_put(out, buf_str(&a->a.id));
        buf_put(out, STR(" ended: auth no longer has it, and strip-owner doesn't file it again."));
    } else if (sstore_is(status, SSTORE_APPROVAL_EXPIRED)) {
        buf_put(out, STR(" request lapsed undecided"));
        if (a->a.request_expires_at > 0) {
            buf_put(out, STR(" at "));
            sproto_clock_at(a->a.request_expires_at, now, out);
        }
        buf_put(out, STR("; strip-owner doesn't file it again."));
    } else {
        buf_put(out, STR(" request "));
        buf_put(out, status);
        buf_put(out, buf_str(&by));
        buf_put(out, STR("."));
    }
    buf_drop(&by);
}

// session's pending grants, by when they were filed, then by key, into list (pointers into the
// store, good until the approvals next change).
struct recs {
    struct allocator *a;
    const struct sstore_approval_rec **items;
    size_t len;
    size_t cap;
};

static bool filed_before(const struct sstore_approval_rec *x, const struct sstore_approval_rec *y) {
    return x->filed < y->filed || (x->filed == y->filed && str_compare(buf_str(&x->key), buf_str(&y->key)) < 0);
}

static void pending_for(const struct sstore_store *s, str session, struct recs *out) {
    *out = (struct recs){0};
    for (size_t i = 0; i < s->approvals.len; i++) {
        const struct sstore_approval_rec *a = &s->approvals.items[i];
        if (!str_eq(buf_str(&a->session), session) || !pending(a)) continue;
        *DECL_PUSH(*out, alloc_heap()) = a;
    }
    for (size_t k = 1; k < out->len; k++) {
        for (size_t j = k; j > 0 && filed_before(out->items[j], out->items[j - 1]); j--) {
            const struct sstore_approval_rec *t = out->items[j];
            out->items[j] = out->items[j - 1];
            out->items[j - 1] = t;
        }
    }
}

static void recs_drop(struct recs *l) {
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
}

static bool approval_next(const struct sstore_store *s, str session, struct sproto_clock now, struct allocator *a,
                          struct sstore_tell *t) {
    const struct sstore_approval_rec *first = nullptr;
    for (size_t i = 0; i < s->approvals.len; i++) {
        const struct sstore_approval_rec *r = &s->approvals.items[i];
        if (str_eq(buf_str(&r->session), session) && !pending(r) && (first == nullptr || r->filed < first->filed)) {
            first = r;
        }
    }
    if (first == nullptr) return false;
    tell_init(t, a, session);
    sstore_grant_outcome(first, now, &t->text);
    buf_put(&t->key, buf_str(&first->key));
    t->approval = true;
    return true;
}

static bool approval_told(struct sstore_store *s, const struct sstore_tell *t) {
    bool found = false;
    size_t i = SSTORE_SEARCH(s->approvals, buf_str(&t->key), &found);
    if (!found) return false;
    struct sstore_approval_rec *a = &s->approvals.items[i];
    if (!str_eq(buf_str(&a->session), buf_str(&t->session)) || pending(a)) return false;
    sstore_approval_rec_drop(a);
    SSTORE_REMOVE(s->approvals, i);
    sstore_moved(s);
    return true;
}

// ---- next and told

struct rows {
    struct allocator *a;
    const struct sstore_row **items;
    size_t len;
    size_t cap;
};

static bool next_locked(struct sstore_store *s, str session, struct allocator *a, struct sstore_tell *out) {
    bool some = false;
    struct buf text;
    buf_init(&text, alloc_heap());
    int64_t last = sstore_asks(s, session, &text);
    if (last != 0) {
        tell_init(out, a, session);
        buf_put(&out->text, buf_str(&text));
        out->asks = last;
        buf_drop(&text);
        return true;
    }
    buf_drop(&text);
    struct rows landed = {0};
    bool flying = false;
    struct buf key;
    buf_init(&key, alloc_heap());
    for (size_t i = 0; i < s->prs.len && !some; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (!is_owner(r, session) || !r->land) continue;
        buf_clear(&key);
        row_key(r, &key);
        bool named = sstore_names_has(&s->continues, buf_str(&key));
        flying = flying || (named && sstore_row_in_flight(r));
        bool told = sstore_names_has(&r->told, session);
        bool done = sstore_row_done(r);
        if (r->problem.len > 0 && !told) {
            tell_init(out, a, session);
            buf_put(&out->text, buf_str(&r->problem));
        } else if (done && !state_is(r, "merged") && !told) {
            tell_init(out, a, session);
            sstore_finished(s, r, &out->text);
        } else {
            if (done && !sstore_row_delivering(r) && !told && named) *DECL_PUSH(landed, alloc_heap()) = r;
            continue;
        }
        buf_put(&out->key, buf_str(&key));
        buf_put(&out->problem, buf_str(&r->problem));
        out->done = done;
        some = true;
    }
    buf_drop(&key);
    if (!some && landed.len > 0 && !flying) {
        for (size_t k = 1; k < landed.len; k++) {
            for (size_t j = k; j > 0 && sstore_row_before(landed.items[j], landed.items[j - 1]); j--) {
                const struct sstore_row *t = landed.items[j];
                landed.items[j] = landed.items[j - 1];
                landed.items[j - 1] = t;
            }
        }
        tell_init(out, a, session);
        buf_put(&out->key, STR(SSTORE_LANDED_KEY));
        out->has_landed = true;
        out->landed.a = a;
        for (size_t k = 0; k < landed.len; k++) {
            if (k > 0) buf_put(&out->text, STR("\n\n"));
            sstore_finished(s, landed.items[k], &out->text);
            struct buf *b = DECL_PUSH(out->landed, a);
            buf_init(b, a);
            row_key(landed.items[k], b);
        }
        some = true;
    }
    if (landed.cap > 0) ALLOC_DROP(landed.a, landed.items, landed.cap);
    if (!some) some = remote_next(s, session, a, out);
    if (!some) some = approval_next(s, session, now_local(), a, out);
    return some;
}

bool sstore_next(struct sstore_store *s, str session, struct allocator *a, struct sstore_tell *out) {
    *out = (struct sstore_tell){0};
    hold(s);
    bool some = next_locked(s, session, a, out);
    release(s);
    return some;
}

static bool told_landed(struct sstore_store *s, const struct sstore_tell *t) {
    bool marked = false;
    str session = buf_str(&t->session);
    for (size_t i = 0; i < t->landed.len; i++) {
        str key = buf_str(&t->landed.items[i]);
        struct sstore_row *r = sstore_row_at(s, key);
        if (r == nullptr || !is_owner(r, session) || !r->land || r->problem.len > 0 || !state_is(r, "merged") ||
            sstore_row_delivering(r) || sstore_names_has(&r->told, session)) {
            continue;
        }
        sstore_names_add(&r->told, session);
        sstore_set_continue(s, key, false);
        marked = true;
    }
    return marked;
}

static bool told_locked(struct sstore_store *s, const struct sstore_tell *t) {
    str session = buf_str(&t->session);
    if (t->asks != 0) {
        for (size_t i = s->asks.len; i > 0; i--) {
            struct sstore_ask_rec *a = &s->asks.items[i - 1];
            if (a->id > t->asks || !str_eq(buf_str(&a->session), session)) continue;
            sstore_ask_drop(a);
            SSTORE_REMOVE(s->asks, i - 1);
        }
        sstore_moved(s);
        return true;
    }
    if (t->remote) return remote_told(s, t);
    if (t->approval) return approval_told(s, t);
    if (t->has_landed) return told_landed(s, t);
    struct sstore_row *r = sstore_row_at(s, buf_str(&t->key));
    if (r == nullptr || !is_owner(r, session) || !r->land || !str_eq(buf_str(&r->problem), buf_str(&t->problem)) ||
        sstore_row_done(r) != t->done || sstore_names_has(&r->told, session)) {
        return false;
    }
    if (t->done && t->problem.len == 0) buf_clear(&r->problem_head);
    sstore_names_add(&r->told, session);
    // Closed without landing: a continue on it has nothing left to wait for.
    if (t->done && !state_is(r, "merged")) sstore_names_remove(&s->continues, buf_str(&t->key));
    sstore_moved(s);
    return true;
}

bool sstore_told(struct sstore_store *s, const struct sstore_tell *t) {
    hold(s);
    bool marked = told_locked(s, t);
    release(s);
    return marked;
}

// ---- deliveries

bool sstore_is_delivering(struct sstore_store *s, const struct sproto_note *n) {
    struct buf key;
    hold(s);
    const struct sstore_row *r = row_of(s, n, &key);
    bool delivering = r != nullptr && sstore_row_delivering(r);
    release(s);
    buf_drop(&key);
    return delivering;
}

void sstore_delivering(struct sstore_store *s, struct allocator *a, struct sstore_delivering_prs *out) {
    *out = (struct sstore_delivering_prs){0};
    hold(s);
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (!sstore_row_delivering(r)) continue;
        struct sstore_delivering_pr *d = DECL_PUSH(*out, a);
        sstore_copy(&sproto_note_decl, &r->note, &d->note, a);
        sstore_copy(&sproto_delivery_decl, &r->delivery, &d->delivery, a);
    }
    release(s);
}

void sstore_delivering_prs_drop(struct sstore_delivering_prs *l) {
    for (size_t i = 0; i < l->len; i++) {
        decl_drop(&sproto_note_decl, &l->items[i].note);
        decl_drop(&sproto_delivery_decl, &l->items[i].delivery);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_delivering_prs){0};
}

static bool same_delivery(const struct sproto_delivery *x, const struct sproto_delivery *y) {
    struct buf a;
    struct buf b;
    buf_init(&a, alloc_heap());
    buf_init(&b, alloc_heap());
    sstore_marshal(&sproto_delivery_decl, x, &a);
    sstore_marshal(&sproto_delivery_decl, y, &b);
    bool same = str_eq(buf_str(&a), buf_str(&b));
    buf_drop(&a);
    buf_drop(&b);
    return same;
}

static bool deliver_locked(struct sstore_store *s, str key, struct sstore_row *r, const struct sproto_delivery *given,
                           str problem) {
    bool continues = r->owner.len > 0 && sstore_names_has(&s->continues, key);
    if (same_delivery(&r->delivery, given) && str_eq(buf_str(&r->problem), problem)) return false;
    struct sproto_delivery d;
    sstore_copy(&sproto_delivery_decl, given, &d, s->a);
    if (!str_eq(buf_str(&r->problem), problem)) {
        put_text(&r->problem, problem);
        buf_clear(&r->problem_head);
        sstore_names_drop(&r->told);
    }
    bool landed = d.done && !r->delivery.done;
    if (d.done && r->delivery.done) {
        d.quiet = r->delivery.quiet;
        d.continues = r->delivery.continues;
    }
    if (landed) {
        sstore_names_drop(&r->told);
        // The release record says a session that chose to go on did (ATC-295).
        d.quiet = !continues;
        d.continues = continues;
        if (d.quiet && r->owner.len > 0) sstore_names_add(&r->told, buf_str(&r->owner));
    }
    decl_drop(&sproto_delivery_decl, &r->delivery);
    r->delivery = d;
    if (landed && state_is(r, "merged") && r->delivery.ticket.len > 0) sstore_add_ticket_record(s, r, !r->delivery.quiet);
    sstore_moved(s);
    return true;
}

bool sstore_deliver(struct sstore_store *s, const struct sproto_note *n, const struct sproto_delivery *d, str problem) {
    struct buf key;
    hold(s);
    struct sstore_row *r = row_of(s, n, &key);
    bool news = r != nullptr && r->land && deliver_locked(s, buf_str(&key), r, d, problem);
    release(s);
    buf_drop(&key);
    return news;
}

// ---- waits

static void remote_hold(const struct sstore_row *r, struct buf *out) {
    buf_put(out, STR("remote wait on "));
    buf_put(out, sstore_path_base(buf_str(&r->note.repo)));
    buf_format(out, " #%lld", (long long)r->note.number);
}

void sstore_waiting(struct sstore_store *s, str session, struct buf *out) {
    hold(s);
    struct recs held;
    pending_for(s, session, &held);
    if (held.len > 0) {
        buf_put(out, buf_str(&held.items[0]->a.kind));
        buf_put(out, STR(" approval"));
        recs_drop(&held);
        release(s);
        return;
    }
    recs_drop(&held);
    const struct sstore_row *first = nullptr;
    const struct sstore_row *remote = nullptr;
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (sstore_row_waits(r, session) && (first == nullptr || sstore_row_before(r, first))) first = r;
        if (sstore_row_remote_waits(r, session) && (remote == nullptr || sstore_row_before(r, remote))) remote = r;
    }
    if (first == nullptr && remote != nullptr) {
        remote_hold(remote, out);
    } else if (first != nullptr && !sstore_row_done(first)) {
        buf_put(out, STR("landing "));
        buf_put(out, sstore_path_base(buf_str(&first->note.repo)));
        buf_format(out, " #%lld", (long long)first->note.number);
    } else if (first != nullptr) {
        sproto_delivery_doing(&first->delivery, sstore_usual_of(s), out);
    }
    release(s);
}

void sstore_waiting_phases(struct sstore_store *s, str session, struct allocator *a, struct sstore_phases *out) {
    *out = (struct sstore_phases){0};
    hold(s);
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (!sstore_row_waits(r, session) && !sstore_row_remote_waits(r, session)) continue;
        struct sstore_phase *p = DECL_PUSH(*out, a);
        p->key = text_of(a, buf_str(&s->prs.items[i].key));
        p->phase = text_of(a, sproto_note_phase(&r->note));
    }
    release(s);
}

void sstore_phases_drop(struct sstore_phases *l) {
    for (size_t i = 0; i < l->len; i++) {
        buf_drop(&l->items[i].key);
        buf_drop(&l->items[i].phase);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_phases){0};
}

void sstore_remote_waits(struct sstore_store *s, str session, struct allocator *a, struct sstore_names *out) {
    *out = (struct sstore_names){.a = a};
    hold(s);
    for (size_t i = 0; i < s->prs.len; i++) {
        if (sstore_row_remote_waits(&s->prs.items[i].row, session)) {
            sstore_names_add(out, buf_str(&s->prs.items[i].key));
        }
    }
    release(s);
}

bool sstore_phase_of(struct sstore_store *s, str session, str repo, int64_t number, struct buf *key,
                     struct buf *phase) {
    hold(s);
    int best = -1;
    size_t at = 0;
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (r->note.number != number || !str_eq(sstore_path_base(buf_str(&r->note.repo)), repo)) continue;
        int rank = is_owner(r, session) ? 2 : sstore_pairs_get(&r->links, session) != nullptr ? 1 : 0;
        // The keys come in order, so on a tie the first stays.
        if (rank > best) {
            best = rank;
            at = i;
        }
    }
    if (best >= 0) {
        buf_put(key, buf_str(&s->prs.items[at].key));
        buf_put(phase, sproto_note_phase(&s->prs.items[at].row.note));
    }
    release(s);
    return best >= 0;
}

STATUS static enum status wait_locked(struct sstore_store *s, str key, struct sstore_row *r, str session,
                                      struct error *err) {
    if (session.len == 0) {
        error_set(err, "a remote wait is a session's: run it in a Claude or Codex conversation");
        return status_failed;
    }
    if (r == nullptr) {
        error_set(err, "%.*s isn't recorded here", (int)key.len, key.ptr);
        return status_failed;
    }
    if (is_owner(r, session)) {
        error_set(err, "this session owns %.*s, so it hears its landing already", (int)key.len, key.ptr);
        return status_failed;
    }
    bool waiting = sstore_pairs_get(&r->waiters, session) != nullptr;
    bool linked = sstore_pairs_get(&r->links, session) != nullptr;
    if (waiting && linked) return status_ok;
    if (!waiting) sstore_pairs_set(&r->waiters, session, STR(""));
    if (!linked) sstore_pairs_set(&r->links, session, STR(""));
    sstore_moved(s);
    return status_ok;
}

STATUS enum status sstore_wait(struct sstore_store *s, const struct sproto_note *n, str session, struct error *err) {
    struct buf key;
    hold(s);
    struct sstore_row *r = row_of(s, n, &key);
    enum status st = wait_locked(s, buf_str(&key), r, session, err);
    release(s);
    buf_drop(&key);
    return st;
}

bool sstore_follow_waited(struct sstore_store *s, const struct sproto_note *n) {
    struct buf key;
    hold(s);
    const struct sstore_row *r = row_of(s, n, &key);
    bool delivering = false;
    if (r != nullptr && r->waiters.len > 0) {
        if (!r->land && state_is(r, "merged")) sstore_mark(s, buf_str(&key));
        delivering = sstore_row_delivering(r);
    }
    release(s);
    buf_drop(&key);
    return delivering;
}

bool sstore_remote_over(struct sstore_store *s, const struct sproto_note *n, str session) {
    struct buf key;
    hold(s);
    const struct sstore_row *r = row_of(s, n, &key);
    bool over = r != nullptr && sstore_pairs_get(&r->waiters, session) != nullptr && sstore_row_remote_over(r);
    release(s);
    buf_drop(&key);
    return over;
}

// ---- approvals

STATUS enum status sstore_add_approval(struct sstore_store *s, str session, const struct sstore_approval *ap,
                                       int64_t filed, struct error *err) {
    struct buf key;
    buf_init(&key, alloc_heap());
    sstore_approval_key(ap, &key);
    hold(s);
    bool found = false;
    size_t at = SSTORE_SEARCH(s->approvals, buf_str(&key), &found);
    enum status st = status_failed;
    if (found) {
        error_set(err, "%.*s %.*s is recorded already", (int)ap->kind.len, ap->kind.ptr, (int)ap->id.len, ap->id.ptr);
    } else {
        st = status_ok;
    }
    if (st == status_ok) {
        struct sstore_approval_rec *r = SSTORE_INSERT(s->approvals, s->a, at);
        r->key = text_of(s->a, buf_str(&key));
        sstore_copy(&sstore_approval_decl, ap, &r->a, s->a);
        r->session = text_of(s->a, session);
        r->filed = filed;
        sstore_copy(&sstore_decision_decl, &(struct sstore_decision){0}, &r->decision, s->a);
        sstore_moved(s);
    }
    release(s);
    buf_drop(&key);
    return st;
}

bool sstore_pending_kind(struct sstore_store *s, str session, str kind, struct allocator *a,
                         struct sstore_approval *out) {
    hold(s);
    struct recs held;
    pending_for(s, session, &held);
    bool found = false;
    for (size_t i = 0; i < held.len && !found; i++) {
        if (str_eq(buf_str(&held.items[i]->a.kind), kind)) {
            sstore_copy(&sstore_approval_decl, &held.items[i]->a, out, a);
            found = true;
        }
    }
    recs_drop(&held);
    release(s);
    return found;
}

void sstore_pending_approvals(struct sstore_store *s, struct allocator *a, struct sstore_pending_approvals *out) {
    *out = (struct sstore_pending_approvals){0};
    hold(s);
    for (size_t i = 0; i < s->approvals.len; i++) {
        const struct sstore_approval_rec *r = &s->approvals.items[i];
        if (!pending(r)) continue;
        struct sstore_pending_approval *p = DECL_PUSH(*out, a);
        p->session = text_of(a, buf_str(&r->session));
        sstore_copy(&sstore_approval_decl, &r->a, &p->approval, a);
    }
    release(s);
}

void sstore_pending_approvals_drop(struct sstore_pending_approvals *l) {
    for (size_t i = 0; i < l->len; i++) {
        buf_drop(&l->items[i].session);
        decl_drop(&sstore_approval_decl, &l->items[i].approval);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_pending_approvals){0};
}

bool sstore_decide(struct sstore_store *s, const struct sstore_approval *ap, const struct sstore_decision *d) {
    struct buf key;
    buf_init(&key, alloc_heap());
    sstore_approval_key(ap, &key);
    hold(s);
    bool found = false;
    size_t at = SSTORE_SEARCH(s->approvals, buf_str(&key), &found);
    bool news = found && pending(&s->approvals.items[at]) && sstore_decided(d);
    if (news) {
        struct sstore_approval_rec *r = &s->approvals.items[at];
        decl_drop(&sstore_decision_decl, &r->decision);
        sstore_copy(&sstore_decision_decl, d, &r->decision, s->a);
        sstore_moved(s);
    }
    release(s);
    buf_drop(&key);
    return news;
}

void sstore_window_approval(struct sstore_store *s, str session, struct buf *out) {
    hold(s);
    struct recs held;
    pending_for(s, session, &held);
    if (held.len > 0) sstore_marshal(&sstore_approval_decl, &held.items[0]->a, out);
    recs_drop(&held);
    release(s);
}

void sstore_approval_posts(struct sstore_store *s, str session, struct sproto_clock now, struct allocator *a,
                           struct sstore_names *posts, struct sstore_names *rows) {
    *posts = (struct sstore_names){0};
    *rows = (struct sstore_names){0};
    hold(s);
    struct recs held;
    pending_for(s, session, &held);
    for (size_t i = 0; i < held.len; i++) {
        struct buf *p = DECL_PUSH(*posts, a);
        buf_init(p, a);
        approval_post(&held.items[i]->a, now, p);
        struct buf *r = DECL_PUSH(*rows, a);
        buf_init(r, a);
        buf_put(r, STR("| "));
        approval_link(&held.items[i]->a, r);
        buf_put(r, STR(" | waiting for Nelson's decision |"));
    }
    recs_drop(&held);
    release(s);
}

// ---- runs

bool sstore_run_over(str status) {
    return sstore_is(status, "success") || sstore_is(status, "failure") || sstore_is(status, "cancelled") ||
           sstore_is(status, "skipped");
}

bool sstore_run_is_over(const struct sstore_run *r) {
    return sstore_run_over(buf_str(&r->status));
}

bool sstore_run_whole(const struct sstore_run *r) {
    return sstore_is(buf_str(&r->first), "waiting") || sstore_is(buf_str(&r->first), "blocked");
}

void sstore_runs_drop(struct sstore_runs *l) {
    for (size_t i = 0; i < l->len; i++) {
        decl_drop(&sstore_run_decl, &l->items[i]);
    }
    if (l->cap > 0) ALLOC_DROP(l->a, l->items, l->cap);
    *l = (struct sstore_runs){0};
}

static struct sstore_run *run_at(const struct sstore_store *s, str repo, int64_t number) {
    for (size_t i = 0; i < s->runs.len; i++) {
        struct sstore_run *r = &s->runs.items[i];
        if (r->number == number && str_eq(buf_str(&r->repo), repo)) return r;
    }
    return nullptr;
}

void sstore_put_run(struct sstore_store *s, str repo, str sha, const struct sproto_run_event *e, int64_t at) {
    hold(s);
    str status = buf_str(&e->status);
    struct sstore_run *r = run_at(s, repo, e->number);
    if (r == nullptr) {
        for (size_t i = s->runs.len; i > 0; i--) {
            if (s->runs.items[i - 1].seen >= at - RUNS_KEPT) continue;
            decl_drop(&sstore_run_decl, &s->runs.items[i - 1]);
            SSTORE_REMOVE(s->runs, i - 1);
        }
        r = DECL_PUSH(s->runs, s->a);
        sstore_copy(&sstore_run_decl, &(struct sstore_run){0}, r, s->a);
        buf_put(&r->repo, repo);
        r->number = e->number;
        r->seen = at;
        buf_put(&r->first, status);
    }
    r->id = e->id;
    put_text(&r->workflow, buf_str(&e->workflow));
    put_text(&r->event, buf_str(&e->event));
    put_text(&r->status, status);
    if (sha.len > 0) put_text(&r->sha, sha);
    if (sstore_is(status, "running") && r->started == 0) {
        r->started = at;
    } else if (sstore_run_over(status) && r->stopped == 0) {
        r->stopped = at;
        if (r->started == 0 && !sstore_is(status, "skipped")) r->started = at;
    } else if (!sstore_run_over(status)) {
        r->stopped = 0;
    }
    release(s);
}

bool sstore_known_run(struct sstore_store *s, str repo, int64_t number, struct allocator *a, struct sstore_run *out) {
    hold(s);
    const struct sstore_run *r = run_at(s, repo, number);
    bool known = r != nullptr && sstore_run_whole(r) && r->seen >= s->runs_from;
    if (known) sstore_copy(&sstore_run_decl, r, out, a);
    release(s);
    return known;
}

void sstore_runs_on(struct sstore_store *s, str repo, str sha, struct allocator *a, struct sstore_runs *out) {
    *out = (struct sstore_runs){0};
    hold(s);
    for (size_t i = 0; i < s->runs.len; i++) {
        const struct sstore_run *r = &s->runs.items[i];
        if (str_eq(buf_str(&r->repo), repo) && str_eq(buf_str(&r->sha), sha)) {
            sstore_copy(&sstore_run_decl, r, DECL_PUSH(*out, a), a);
        }
    }
    release(s);
    // Newest first.
    for (size_t k = 1; k < out->len; k++) {
        for (size_t j = k; j > 0 && out->items[j - 1].number < out->items[j].number; j--) {
            struct sstore_run t = out->items[j];
            out->items[j] = out->items[j - 1];
            out->items[j - 1] = t;
        }
    }
}

void sstore_set_runs_from(struct sstore_store *s, int64_t at) {
    hold(s);
    s->runs_from = at;
    release(s);
}

// ---- the held post

static void heading_of(const struct sproto_note *n, bool remote, struct buf *out) {
    if (remote) {
        sproto_remote_holding(n, out);
    } else {
        sproto_hold_heading(n, out);
    }
}

void sstore_hold_post(struct sstore_store *s, str key, bool remote, struct sproto_hide hide, struct sproto_clock now,
                      struct buf *out) {
    hold(s);
    const struct sstore_row *r = sstore_row_at(s, key);
    if (r != nullptr) {
        struct sproto_note n;
        sstore_view(s, r, alloc_heap(), &n);
        struct buf head;
        buf_init(&head, alloc_heap());
        heading_of(&n, remote, &head);
        sproto_headed_hold_post(buf_str(&head), &n, &r->delivery, s->has_ci_load ? &s->ci_load : nullptr,
                                sstore_usual_of(s), hide, now, out);
        buf_drop(&head);
        decl_drop(&sproto_note_decl, &n);
    }
    release(s);
}

bool sstore_hold_line(struct sstore_store *s, str key, bool remote, struct buf *link, struct buf *heading) {
    hold(s);
    const struct sstore_row *r = sstore_row_at(s, key);
    if (r != nullptr) {
        struct sproto_note n;
        sstore_view(s, r, alloc_heap(), &n);
        sproto_pr_link(&n, link);
        size_t from = heading->len;
        heading_of(&n, remote, heading);
        // Its first letter in lower case; the headings begin in ASCII.
        if (heading->len > from && heading->ptr[from] >= 'A' && heading->ptr[from] <= 'Z') {
            heading->ptr[from] = (char)(heading->ptr[from] - 'A' + 'a');
        }
        decl_drop(&sproto_note_decl, &n);
    }
    release(s);
    return r != nullptr;
}
