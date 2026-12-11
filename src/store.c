// The records on disk and in memory (store.rs): the Go's store.go, land.go, own.go, deliver.go,
// wait.go, timing.go and the smaller record files, one function to one function. Every change is
// written through to SQLite before it is answered, in the Go's tables and columns.
#include "internal.h"

#include <stdio.h>
#include <stdlib.h>

// A PR's stages column, as the Go's stageTimes reads it.
#define SSTORE_STAGES(X)                                                                                               \
    X(i64, ci_started, "ciStarted")                                                                                \
    X(i64, ci_finished, "ciFinished")                                                                              \
    X(string, merge, "merge")                                                                                      \
    X(string, release, "release")                                                                                  \
    X(i64, release_started, "releaseStarted")                                                                      \
    X(i64, released, "released")                                                                                   \
    X(string, release_run, "releaseRun")
DECL_RECORD(sstore_stages, SSTORE_STAGES);
DECL_DESCRIBE(sstore_stages, SSTORE_STAGES, .defaulted = true, .null_empty = true);

DECL_DESCRIBE(sstore_cursor, SSTORE_CURSOR, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(sstore_approval, SSTORE_APPROVAL, .defaulted = true, .null_empty = true);
DECL_DESCRIBE(sstore_decision, SSTORE_DECISION, .defaulted = true, .null_empty = true);

static const char schema[] = "\n"
    "CREATE TABLE IF NOT EXISTS prs (\n"
    "\tkey TEXT PRIMARY KEY, host TEXT NOT NULL, repo TEXT NOT NULL, number INTEGER NOT NULL,\n"
    "\ttitle TEXT NOT NULL, url TEXT NOT NULL, state TEXT NOT NULL, detail TEXT NOT NULL,\n"
    "\tupdated INTEGER NOT NULL, stale INTEGER NOT NULL);\n"
    "CREATE TABLE IF NOT EXISTS links (\n"
    "\tkey TEXT NOT NULL, session TEXT NOT NULL, pane TEXT NOT NULL, PRIMARY KEY (key, session));\n"
    "CREATE TABLE IF NOT EXISTS history (\n"
    "\tsession TEXT NOT NULL, updated INTEGER NOT NULL, state TEXT NOT NULL, detail TEXT NOT NULL,\n"
    "\trepo TEXT NOT NULL, number INTEGER NOT NULL, url TEXT NOT NULL);\n"
    "CREATE INDEX IF NOT EXISTS history_session ON history (session);\n"
    "CREATE TABLE IF NOT EXISTS conversations (id TEXT PRIMARY KEY, version INTEGER NOT NULL, state BLOB NOT "
    "NULL);"
    // LAND_SCHEMA
    "\n"
    "CREATE TABLE IF NOT EXISTS landing (\n"
    "\tkey TEXT PRIMARY KEY, problem TEXT NOT NULL, delivery TEXT NOT NULL DEFAULT '',\n"
    "\tproblem_head TEXT NOT NULL DEFAULT '');\n"
    "CREATE TABLE IF NOT EXISTS land_told (key TEXT NOT NULL, session TEXT NOT NULL, PRIMARY KEY (key, session));\n"
    "CREATE TABLE IF NOT EXISTS land_continue_pr (key TEXT PRIMARY KEY);\n"
    "CREATE TABLE IF NOT EXISTS land_order (key TEXT PRIMARY KEY, handed INTEGER NOT NULL);\n"
    "DROP TABLE IF EXISTS land_alerts;"
    // ASK_SCHEMA
    "\n"
    "CREATE TABLE IF NOT EXISTS ask (\n"
    "\tid INTEGER PRIMARY KEY AUTOINCREMENT, session TEXT NOT NULL, text TEXT NOT NULL);"
    // TIMING_SCHEMA
    "\n"
    "CREATE TABLE IF NOT EXISTS timings (\n"
    "\trepo TEXT NOT NULL, name TEXT NOT NULL, source TEXT NOT NULL, seconds INTEGER NOT NULL,\n"
    "\tat INTEGER NOT NULL, PRIMARY KEY (repo, name, source));"
    // ACCOUNT_SCHEMA
    "\n"
    "CREATE TABLE IF NOT EXISTS account (\n"
    "\tprovider TEXT PRIMARY KEY, observed INTEGER NOT NULL, reading BLOB NOT NULL);"
    // CURSOR_SCHEMA
    "\n"
    "CREATE TABLE IF NOT EXISTS stream_cursor (\n"
    "\ttopic TEXT PRIMARY KEY, id TEXT NOT NULL, time INTEGER NOT NULL);"
    // RUNS_SCHEMA
    "\n"
    "CREATE TABLE IF NOT EXISTS runs (\n"
    "\trepo TEXT NOT NULL, number INTEGER NOT NULL, id INTEGER NOT NULL, workflow TEXT NOT NULL,\n"
    "\tevent TEXT NOT NULL, status TEXT NOT NULL, first TEXT NOT NULL, sha TEXT NOT NULL,\n"
    "\tseen INTEGER NOT NULL, started INTEGER NOT NULL, stopped INTEGER NOT NULL,\n"
    "\tPRIMARY KEY (repo, number));\n"
    "CREATE INDEX IF NOT EXISTS runs_sha ON runs (repo, sha);\n"
    "CREATE TABLE IF NOT EXISTS stream_meta (key TEXT PRIMARY KEY, value INTEGER NOT NULL);"
    // CI_LOAD_SCHEMA
    "\n"
    "CREATE TABLE IF NOT EXISTS ci_load (\n"
    "\tid INTEGER PRIMARY KEY CHECK (id = 1), reading BLOB NOT NULL);"
    // WAIT_SCHEMA
    "CREATE TABLE IF NOT EXISTS land_waiters (\n"
    "\tkey TEXT NOT NULL, session TEXT NOT NULL, heard TEXT NOT NULL DEFAULT '', PRIMARY KEY (key, session));"
    // APPROVAL_SCHEMA
    "CREATE TABLE IF NOT EXISTS approvals (\n"
    "\tkind TEXT NOT NULL, id TEXT NOT NULL, session TEXT NOT NULL, approve_url TEXT NOT NULL,\n"
    "\trequest_expires_at INTEGER NOT NULL, reason TEXT NOT NULL, minutes INTEGER NOT NULL,\n"
    "\tfiled INTEGER NOT NULL, outcome TEXT NOT NULL DEFAULT '', decided_by TEXT NOT NULL DEFAULT '',\n"
    "\tgrant_expires_at INTEGER NOT NULL DEFAULT 0, scope TEXT NOT NULL DEFAULT '', PRIMARY KEY (kind, id));"
    // TICKET_SCHEMA
    "CREATE TABLE IF NOT EXISTS ticket_records (\n"
    "\tkey TEXT PRIMARY KEY, ticket TEXT NOT NULL, text TEXT NOT NULL, close INTEGER NOT NULL,\n"
    "\tcommented INTEGER NOT NULL DEFAULT 0);";

static const char own_schema[] = "CREATE TABLE IF NOT EXISTS land_owner (key TEXT PRIMARY KEY, session TEXT NOT NULL);";

// The kind a request to go on after landing had before a session chose it itself (ATC-295).
#define SSTORE_APPROVAL_CONTINUE "continue"

bool sstore_is(str s, const char *literal) {
    return str_eq(s, str_from(literal));
}

int64_t sstore_now_nanos(void) {
    return platform_unix_ns();
}

// ---- SQLite in the Go driver's words

void sstore_sql_error(sqlite3 *db, struct error *err) {
    int rc = sqlite3_extended_errcode(db);
    const char *text = sqlite3_errstr(rc);
    const char *msg = sqlite3_errmsg(db);
    const char *busy = rc == SQLITE_BUSY ? " (SQLITE_BUSY)" : "";
    if (msg != nullptr && strcmp(msg, text) != 0) {
        error_set(err, "%s: %s (%d)%s", text, msg, rc, busy);
    } else {
        error_set(err, "%s (%d)%s", text, rc, busy);
    }
}

static int bind(sqlite3_stmt *st, const struct sstore_arg *args, size_t count) {
    for (size_t i = 0; i < count; i++) {
        int at = (int)i + 1;
        int rc = SQLITE_OK;
        const struct sstore_arg *x = &args[i];
        switch (x->kind) {
        case sstore_arg_text:
            rc = sqlite3_bind_text64(st, at, x->s.len > 0 ? x->s.ptr : "", x->s.len, SQLITE_TRANSIENT, SQLITE_UTF8);
            break;
        case sstore_arg_int:
            rc = sqlite3_bind_int64(st, at, x->i);
            break;
        case sstore_arg_blob:
            rc = x->s.len > 0 ? sqlite3_bind_blob64(st, at, x->s.ptr, x->s.len, SQLITE_TRANSIENT)
                              : sqlite3_bind_zeroblob(st, at, 0);
            break;
        case sstore_arg_null:
            rc = sqlite3_bind_null(st, at);
            break;
        }
        if (rc != SQLITE_OK) return rc;
    }
    return SQLITE_OK;
}

STATUS enum status sstore_query(sqlite3 *db, const char *sql, const struct sstore_arg *args, size_t count,
                            sqlite3_stmt **out, struct error *err) {
    *out = nullptr;
    sqlite3_stmt *st = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) != SQLITE_OK || bind(st, args, count) != SQLITE_OK) {
        sstore_sql_error(db, err);
        sqlite3_finalize(st);
        return status_failed;
    }
    *out = st;
    return status_ok;
}

STATUS enum status sstore_step(sqlite3 *db, sqlite3_stmt *st, bool *row, struct error *err) {
    int rc = sqlite3_step(st);
    *row = rc == SQLITE_ROW;
    if (rc == SQLITE_ROW || rc == SQLITE_DONE) return status_ok;
    sstore_sql_error(db, err);
    return status_failed;
}

STATUS enum status sstore_exec(sqlite3 *db, const char *sql, const struct sstore_arg *args, size_t count, struct error *err) {
    sqlite3_stmt *st = nullptr;
    if (sstore_query(db, sql, args, count, &st, err) != status_ok) return status_failed;
    bool row = true;
    enum status s = status_ok;
    while (row && s == status_ok) {
        s = sstore_step(db, st, &row, err);
    }
    sqlite3_finalize(st);
    return s;
}

STATUS enum status sstore_batch(sqlite3 *db, const char *sql, struct error *err) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) {
        sstore_sql_error(db, err);
        return status_failed;
    }
    return status_ok;
}

STATUS enum status sstore_count(sqlite3 *db, const char *sql, const struct sstore_arg *args, size_t count, int64_t *out,
                            struct error *err) {
    *out = 0;
    sqlite3_stmt *st = nullptr;
    if (sstore_query(db, sql, args, count, &st, err) != status_ok) return status_failed;
    bool row = false;
    enum status s = sstore_step(db, st, &row, err);
    if (s == status_ok && row) {
        *out = sqlite3_column_int64(st, 0);
    } else if (s == status_ok) {
        error_set(err, "sql: no rows in result set");
        s = status_failed;
    }
    sqlite3_finalize(st);
    return s;
}

void sstore_column(sqlite3_stmt *st, int i, struct buf *out) {
    const void *p = sqlite3_column_blob(st, i);
    int n = sqlite3_column_bytes(st, i);
    if (p != nullptr && n > 0) buf_put(out, (str){p, (size_t)n});
}

int64_t sstore_column_int(sqlite3_stmt *st, int i) {
    return sqlite3_column_int64(st, i);
}

STATUS enum status sstore_begin(sqlite3 *db, struct error *err) {
    return sstore_batch(db, "BEGIN DEFERRED", err);
}

STATUS enum status sstore_commit(sqlite3 *db, struct error *err) {
    if (sstore_batch(db, "COMMIT", err) != status_ok) {
        sstore_rollback(db);
        return status_failed;
    }
    return status_ok;
}

void sstore_rollback(sqlite3 *db) {
    if (sqlite3_get_autocommit(db) == 0) (void)sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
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

// The stages column: the note's stage times, each left out when empty.
static void stages_json(const struct sproto_note *n, struct buf *out) {
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_object_begin(&w);
    if (n->ci_started != 0) {
        decl_json_key(&w, STR("ciStarted"));
        decl_json_i64(&w, n->ci_started);
    }
    if (n->ci_finished != 0) {
        decl_json_key(&w, STR("ciFinished"));
        decl_json_i64(&w, n->ci_finished);
    }
    if (n->merge.len > 0) {
        decl_json_key(&w, STR("merge"));
        decl_json_string(&w, buf_str(&n->merge));
    }
    if (n->release.len > 0) {
        decl_json_key(&w, STR("release"));
        decl_json_string(&w, buf_str(&n->release));
    }
    if (n->release_started != 0) {
        decl_json_key(&w, STR("releaseStarted"));
        decl_json_i64(&w, n->release_started);
    }
    if (n->released != 0) {
        decl_json_key(&w, STR("released"));
        decl_json_i64(&w, n->released);
    }
    if (n->release_run.len > 0) {
        decl_json_key(&w, STR("releaseRun"));
        decl_json_string(&w, buf_str(&n->release_run));
    }
    decl_json_object_end(&w);
}

// The checks column: a list as Go writes a nil slice, null when empty.
static void checks_json(const struct sproto_note *n, struct buf *out) {
    if (n->checks.len == 0) {
        buf_put(out, STR("null"));
        return;
    }
    struct decl_json_writer w;
    decl_json_writer_init(&w, out, decl_json_compact);
    decl_json_array_begin(&w);
    for (size_t i = 0; i < n->checks.len; i++) {
        decl_json_value(&w, &sproto_check_decl, &n->checks.items[i]);
    }
    decl_json_array_end(&w);
}

// ---- writing through

STATUS enum status sstore_write_row(sqlite3 *db, const struct sstore_row *r, struct error *err) {
    struct buf key;
    struct buf checks;
    struct buf stages;
    buf_init(&key, alloc_heap());
    buf_init(&checks, alloc_heap());
    buf_init(&stages, alloc_heap());
    sproto_note_key(&r->note, &key);
    checks_json(&r->note, &checks);
    stages_json(&r->note, &stages);
    const struct sproto_note *n = &r->note;
    enum status s = sstore_exec(
        db,
        "INSERT INTO prs (key, host, repo, number, title, url, state, detail, updated, stale, head, checks, opened, "
        "merged, stages, queue, ahead)\n"
        "\t\tVALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)\n"
        "\t\tON CONFLICT (key) DO UPDATE SET title = excluded.title, url = excluded.url, state = excluded.state,\n"
        "\t\tdetail = excluded.detail, updated = excluded.updated, stale = excluded.stale, head = excluded.head,\n"
        "\t\tchecks = excluded.checks, opened = excluded.opened, merged = excluded.merged, stages = excluded.stages,\n"
        "\t\tqueue = excluded.queue, ahead = excluded.ahead",
        SSTORE_ARGS(SSTORE_TEXT(buf_str(&key)), SSTORE_TEXT(buf_str(&n->host)), SSTORE_TEXT(buf_str(&n->repo)), SSTORE_INT(n->number),
                SSTORE_TEXT(buf_str(&n->title)), SSTORE_TEXT(buf_str(&n->url)), SSTORE_TEXT(buf_str(&n->state)),
                SSTORE_TEXT(buf_str(&n->detail)), SSTORE_INT(n->updated), SSTORE_INT(r->stale ? 1 : 0),
                SSTORE_TEXT(buf_str(&n->head)), SSTORE_TEXT(buf_str(&checks)), SSTORE_INT(n->opened), SSTORE_INT(n->merged),
                SSTORE_TEXT(buf_str(&stages)), SSTORE_TEXT(buf_str(&n->queue)), SSTORE_TEXT(buf_str(&n->ahead))),
        err);
    buf_drop(&key);
    buf_drop(&checks);
    buf_drop(&stages);
    return s;
}

STATUS enum status sstore_write_link(sqlite3 *db, str key, str session, str pane, struct error *err) {
    return sstore_exec(db,
                   "INSERT INTO links (key, session, pane) VALUES (?, ?, ?)\n"
                   "\t\tON CONFLICT (key, session) DO UPDATE SET pane = excluded.pane",
                   SSTORE_ARGS(SSTORE_TEXT(key), SSTORE_TEXT(session), SSTORE_TEXT(pane)), err);
}

STATUS enum status sstore_write_history(sqlite3 *db, str session, const struct sproto_note *n, struct error *err) {
    return sstore_exec(db,
                   "INSERT INTO history (session, updated, state, detail, repo, number, url) VALUES (?, ?, ?, ?, ?, "
                   "?, ?)",
                   SSTORE_ARGS(SSTORE_TEXT(session), SSTORE_INT(n->updated), SSTORE_TEXT(buf_str(&n->state)),
                           SSTORE_TEXT(buf_str(&n->detail)), SSTORE_TEXT(buf_str(&n->repo)), SSTORE_INT(n->number),
                           SSTORE_TEXT(buf_str(&n->url))),
                   err);
}

STATUS enum status sstore_trim_history(sqlite3 *db, str session, struct error *err) {
    return sstore_exec(db,
                   "DELETE FROM history WHERE session = ? AND rowid NOT IN\n"
                   "\t\t(SELECT rowid FROM history WHERE session = ? ORDER BY rowid DESC LIMIT ?)",
                   SSTORE_ARGS(SSTORE_TEXT(session), SSTORE_TEXT(session), SSTORE_INT(SSTORE_HISTORY_KEPT)), err);
}

STATUS enum status sstore_write_timings(sqlite3 *db, const struct sproto_timing *times, size_t count, struct error *err) {
    for (size_t i = 0; i < count; i++) {
        const struct sproto_timing *t = &times[i];
        str repo = buf_str(&t->repo);
        str name = buf_str(&t->name);
        if (sstore_exec(db, "INSERT OR IGNORE INTO timings (repo, name, source, seconds, at) VALUES (?, ?, ?, ?, ?)",
                    SSTORE_ARGS(SSTORE_TEXT(repo), SSTORE_TEXT(name), SSTORE_TEXT(buf_str(&t->source)), SSTORE_INT(t->seconds),
                            SSTORE_INT(t->at)),
                    err) != status_ok ||
            sstore_exec(db,
                    "DELETE FROM timings WHERE repo = ? AND name = ? AND rowid NOT IN\n"
                    "\t\t\t(SELECT rowid FROM timings WHERE repo = ? AND name = ? ORDER BY at DESC LIMIT ?)",
                    SSTORE_ARGS(SSTORE_TEXT(repo), SSTORE_TEXT(name), SSTORE_TEXT(repo), SSTORE_TEXT(name),
                            SSTORE_INT(SSTORE_TIMINGS_KEPT)),
                    err) != status_ok) {
            return status_failed;
        }
    }
    return status_ok;
}

STATUS enum status sstore_write_owner(sqlite3 *db, str key, str session, struct error *err) {
    if (session.len == 0) {
        return sstore_exec(db, "DELETE FROM land_owner WHERE key = ?", SSTORE_ARGS(SSTORE_TEXT(key)), err);
    }
    return sstore_exec(db,
                   "INSERT INTO land_owner (key, session) VALUES (?, ?)\n"
                   "\t\tON CONFLICT (key) DO UPDATE SET session = excluded.session",
                   SSTORE_ARGS(SSTORE_TEXT(key), SSTORE_TEXT(session)), err);
}

STATUS enum status sstore_write_landing(const struct sstore_store *s, const struct sstore_row *r, struct error *err) {
    struct buf key;
    buf_init(&key, alloc_heap());
    sproto_note_key(&r->note, &key);
    enum status st = sstore_begin(s->db, err);
    if (st == status_ok) {
        st = sstore_exec(s->db,
                     "INSERT INTO landing (key, problem, problem_head) VALUES (?, ?, ?)\n"
                     "\t\tON CONFLICT (key) DO UPDATE SET problem = excluded.problem, problem_head = "
                     "excluded.problem_head",
                     SSTORE_ARGS(SSTORE_TEXT(buf_str(&key)), SSTORE_TEXT(buf_str(&r->problem)), SSTORE_TEXT(buf_str(&r->problem_head))),
                     err);
    }
    if (st == status_ok) {
        st = sstore_exec(s->db, "DELETE FROM land_told WHERE key = ?", SSTORE_ARGS(SSTORE_TEXT(buf_str(&key))), err);
    }
    for (size_t i = 0; st == status_ok && i < r->told.len; i++) {
        st = sstore_exec(s->db, "INSERT INTO land_told (key, session) VALUES (?, ?)",
                     SSTORE_ARGS(SSTORE_TEXT(buf_str(&key)), SSTORE_TEXT(buf_str(&r->told.items[i]))), err);
    }
    if (st == status_ok) {
        st = sstore_commit(s->db, err);
    } else {
        sstore_rollback(s->db);
    }
    buf_drop(&key);
    return st;
}

STATUS enum status sstore_write_delivery(const struct sstore_store *s, const struct sstore_row *r, struct error *err) {
    struct buf key;
    struct buf data;
    buf_init(&key, alloc_heap());
    buf_init(&data, alloc_heap());
    sproto_note_key(&r->note, &key);
    sstore_marshal(&sproto_delivery_decl, &r->delivery, &data);
    enum status st = sstore_exec(s->db, "UPDATE landing SET delivery = ? WHERE key = ?",
                             SSTORE_ARGS(SSTORE_TEXT(buf_str(&data)), SSTORE_TEXT(buf_str(&key))), err);
    buf_drop(&key);
    buf_drop(&data);
    return st;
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
    sstore_copy(&sproto_note_decl, n, e, s->a);
    buf_clear(&e->session);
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

STATUS enum status sstore_mark(struct sstore_store *s, str key, struct error *err) {
    struct sstore_row *r = sstore_row_at(s, key);
    if (r == nullptr || r->land) return status_ok;
    r->land = true;
    r->handed = sstore_now_nanos();
    struct buf k;
    buf_init(&k, alloc_heap());
    sproto_note_key(&r->note, &k);
    enum status st = sstore_exec(s->db, "INSERT OR REPLACE INTO land_order (key, handed) VALUES (?, ?)",
                             SSTORE_ARGS(SSTORE_TEXT(buf_str(&k)), SSTORE_INT(r->handed)), err);
    buf_drop(&k);
    if (st != status_ok || sstore_write_landing(s, r, err) != status_ok) return status_failed;
    return sstore_write_delivery(s, r, err);
}

STATUS enum status sstore_claim(struct sstore_store *s, str key, str session, bool *took, struct error *err) {
    *took = false;
    struct sstore_row *r = sstore_row_at(s, key);
    if (r == nullptr || session.len == 0 || r->owner.len > 0) return status_ok;
    if (sstore_begin(s->db, err) != status_ok) return status_failed;
    if (sstore_write_owner(s->db, key, session, err) != status_ok) {
        sstore_rollback(s->db);
        return status_failed;
    }
    if (sstore_commit(s->db, err) != status_ok) return status_failed;
    buf_clear(&r->owner);
    buf_put(&r->owner, session);
    *took = true;
    return status_ok;
}

STATUS enum status sstore_set_continue(struct sstore_store *s, str key, bool on, struct error *err) {
    if (on) {
        if (sstore_exec(s->db, "INSERT OR IGNORE INTO land_continue_pr (key) VALUES (?)", SSTORE_ARGS(SSTORE_TEXT(key)), err) !=
            status_ok) {
            return status_failed;
        }
        sstore_names_add(&s->continues, key);
        return status_ok;
    }
    if (sstore_exec(s->db, "DELETE FROM land_continue_pr WHERE key = ?", SSTORE_ARGS(SSTORE_TEXT(key)), err) != status_ok) {
        return status_failed;
    }
    sstore_names_remove(&s->continues, key);
    return status_ok;
}

STATUS enum status sstore_continue_in_flight(struct sstore_store *s, str session, struct error *err) {
    struct sstore_names keys = {0};
    for (size_t i = 0; i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (str_eq(buf_str(&r->owner), session) && sstore_row_in_flight(r)) {
            struct buf k;
            buf_init(&k, alloc_heap());
            sproto_note_key(&r->note, &k);
            sstore_names_add(&keys, buf_str(&k));
            buf_drop(&k);
        }
    }
    enum status st = status_ok;
    for (size_t i = 0; st == status_ok && i < keys.len; i++) {
        st = sstore_set_continue(s, buf_str(&keys.items[i]), true, err);
    }
    sstore_names_drop(&keys);
    return st;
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

STATUS enum status sstore_add_ticket_record(const struct sstore_store *s, const struct sstore_row *r, bool keep_open,
                                        struct error *err) {
    struct buf key;
    struct buf post;
    struct buf text;
    buf_init(&key, alloc_heap());
    buf_init(&post, alloc_heap());
    buf_init(&text, alloc_heap());
    sproto_note_key(&r->note, &key);
    sstore_finished(s, r, &post);
    sstore_ticket_text(buf_str(&post), &text);
    enum status st = sstore_exec(s->db,
                             "INSERT INTO ticket_records (key, ticket, text, close) VALUES (?, ?, ?, ?)\n"
                             "\t\tON CONFLICT (key) DO UPDATE SET ticket = excluded.ticket, text = excluded.text, "
                             "close = excluded.close, commented = 0",
                             SSTORE_ARGS(SSTORE_TEXT(buf_str(&key)), SSTORE_TEXT(buf_str(&r->delivery.ticket)),
                                     SSTORE_TEXT(buf_str(&text)), SSTORE_INT(keep_open ? 0 : 1)),
                             err);
    buf_drop(&key);
    buf_drop(&post);
    buf_drop(&text);
    return st;
}

STATUS enum status sstore_asks(const struct sstore_store *s, str session, struct buf *text, int64_t *last, struct error *err) {
    *last = 0;
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db, "SELECT id, text FROM ask WHERE session = ? ORDER BY id", SSTORE_ARGS(SSTORE_TEXT(session)), &st,
                 err) != status_ok) {
        return status_failed;
    }
    bool row = true;
    bool first = true;
    enum status rc = status_ok;
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        if (!first) buf_put(text, STR("\n\n"));
        first = false;
        *last = sstore_column_int(st, 0);
        sstore_column(st, 1, text);
    }
    sqlite3_finalize(st);
    return rc;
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

// ---- opening

// Adds the scope an older database's approvals don't have (ATC-293).
STATUS static enum status approval_columns(sqlite3 *db, struct error *err) {
    int64_t have = 0;
    if (sstore_count(db, "SELECT COUNT(*) FROM pragma_table_info('approvals') WHERE name = 'scope'", nullptr, 0, &have,
                 err) != status_ok) {
        return status_failed;
    }
    if (have == 0) {
        return sstore_exec(db, "ALTER TABLE approvals ADD COLUMN scope TEXT NOT NULL DEFAULT ''", nullptr, 0, err);
    }
    return status_ok;
}

// Adds what a database made before checks were kept doesn't have.
STATUS static enum status pr_columns(sqlite3 *db, struct error *err) {
    sqlite3_stmt *st = nullptr;
    if (sstore_query(db, "SELECT name FROM pragma_table_info('prs')", nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    struct sstore_names have = {0};
    bool row = true;
    enum status rc = status_ok;
    while (rc == status_ok) {
        rc = sstore_step(db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct buf name;
        buf_init(&name, alloc_heap());
        sstore_column(st, 0, &name);
        sstore_names_add(&have, buf_str(&name));
        buf_drop(&name);
    }
    sqlite3_finalize(st);
    static const char *const columns[] = {
        "head TEXT NOT NULL DEFAULT ''",   "checks TEXT NOT NULL DEFAULT ''", "opened INTEGER NOT NULL DEFAULT 0",
        "merged INTEGER NOT NULL DEFAULT 0", "stages TEXT NOT NULL DEFAULT ''", "queue TEXT NOT NULL DEFAULT ''",
        "ahead TEXT NOT NULL DEFAULT ''",
    };
    for (size_t i = 0; rc == status_ok && i < sizeof columns / sizeof columns[0]; i++) {
        str column = str_from(columns[i]);
        str name = str_slice(column, 0, str_find(column, STR(" ")));
        if (sstore_names_has(&have, name)) continue;
        char sql[128];
        snprintf(sql, sizeof sql, "ALTER TABLE prs ADD COLUMN %s", columns[i]);
        rc = sstore_exec(db, sql, nullptr, 0, err);
    }
    sstore_names_drop(&have);
    return rc;
}

STATUS static enum status load(struct sstore_store *s, struct error *err) {
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db,
                 "SELECT host, repo, number, title, url, state, detail, updated, stale, head, checks, opened, merged, "
                 "stages, queue, ahead FROM prs",
                 nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    bool row = true;
    enum status rc = status_ok;
    struct buf text;
    buf_init(&text, alloc_heap());
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct sstore_row r = {0};
        sstore_copy(&sproto_note_decl, &(struct sproto_note){0}, &r.note, s->a);
        struct sproto_note *n = &r.note;
        sstore_column(st, 0, &n->host);
        sstore_column(st, 1, &n->repo);
        n->number = sstore_column_int(st, 2);
        sstore_column(st, 3, &n->title);
        sstore_column(st, 4, &n->url);
        sstore_column(st, 5, &n->state);
        sstore_column(st, 6, &n->detail);
        n->updated = sstore_column_int(st, 7);
        r.stale = sstore_column_int(st, 8) != 0;
        sstore_column(st, 9, &n->head);
        n->opened = sstore_column_int(st, 11);
        n->merged = sstore_column_int(st, 12);
        sstore_column(st, 14, &n->queue);
        sstore_column(st, 15, &n->ahead);
        buf_clear(&text);
        sstore_column(st, 10, &text);
        if (text.len > 0) {
            sstore_list_drop(&sproto_check_decl, &n->checks);
            rc = decl_json_read_list(&sproto_check_decl, buf_str(&text), &n->checks, s->a, err);
        }
        buf_clear(&text);
        sstore_column(st, 13, &text);
        if (rc == status_ok && text.len > 0) {
            struct sstore_stages stages = {0};
            rc = decl_json_read(&sstore_stages_decl, buf_str(&text), &stages, alloc_heap(), err);
            if (rc == status_ok) {
                n->ci_started = stages.ci_started;
                n->ci_finished = stages.ci_finished;
                buf_put(&n->merge, buf_str(&stages.merge));
                buf_put(&n->release, buf_str(&stages.release));
                n->release_started = stages.release_started;
                n->released = stages.released;
                buf_put(&n->release_run, buf_str(&stages.release_run));
            }
            decl_drop(&sstore_stages_decl, &stages);
        }
        if (rc != status_ok) {
            decl_drop(&sproto_note_decl, &r.note);
            break;
        }
        buf_init(&r.problem, s->a);
        buf_init(&r.problem_head, s->a);
        buf_init(&r.owner, s->a);
        struct buf key;
        buf_init(&key, alloc_heap());
        sproto_note_key(&r.note, &key);
        bool found = false;
        size_t i = SSTORE_SEARCH(s->prs, buf_str(&key), &found);
        if (found) {
            sstore_row_drop(&s->prs.items[i].row);
            s->prs.items[i].row = r;
        } else {
            struct sstore_keyed_row *e = SSTORE_INSERT(s->prs, s->a, i);
            buf_init(&e->key, s->a);
            buf_put(&e->key, buf_str(&key));
            e->row = r;
        }
        buf_drop(&key);
    }
    sqlite3_finalize(st);
    if (rc != status_ok) {
        buf_drop(&text);
        return rc;
    }

    if (sstore_query(s->db, "SELECT key, session, pane FROM links", nullptr, 0, &st, err) != status_ok) {
        buf_drop(&text);
        return status_failed;
    }
    struct buf session;
    struct buf pane;
    buf_init(&session, alloc_heap());
    buf_init(&pane, alloc_heap());
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        buf_clear(&text);
        buf_clear(&session);
        buf_clear(&pane);
        sstore_column(st, 0, &text);
        sstore_column(st, 1, &session);
        sstore_column(st, 2, &pane);
        struct sstore_row *r = sstore_row_at(s, buf_str(&text));
        if (r != nullptr) sstore_pairs_set(&r->links, buf_str(&session), buf_str(&pane));
    }
    sqlite3_finalize(st);
    buf_drop(&session);
    buf_drop(&pane);
    buf_drop(&text);
    if (rc != status_ok) return rc;

    if (sstore_query(s->db, "SELECT session, updated, state, detail, repo, number, url FROM history ORDER BY rowid",
                 nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct sproto_note n;
        sstore_copy(&sproto_note_decl, &(struct sproto_note){0}, &n, alloc_heap());
        sstore_column(st, 0, &n.session);
        n.updated = sstore_column_int(st, 1);
        sstore_column(st, 2, &n.state);
        sstore_column(st, 3, &n.detail);
        sstore_column(st, 4, &n.repo);
        n.number = sstore_column_int(st, 5);
        sstore_column(st, 6, &n.url);
        bool found = false;
        size_t i = SSTORE_SEARCH(s->history, buf_str(&n.session), &found);
        if (!found) {
            struct sstore_history *h = SSTORE_INSERT(s->history, s->a, i);
            buf_init(&h->session, s->a);
            buf_put(&h->session, buf_str(&n.session));
        }
        struct sproto_note *e = DECL_PUSH(s->history.items[i].list, s->a);
        sstore_copy(&sproto_note_decl, &n, e, s->a);
        decl_drop(&sproto_note_decl, &n);
    }
    sqlite3_finalize(st);
    if (rc != status_ok) return rc;

    if (sstore_query(s->db, "SELECT id, version, state FROM conversations", nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct buf id;
        buf_init(&id, alloc_heap());
        sstore_column(st, 0, &id);
        bool found = false;
        size_t i = SSTORE_SEARCH(s->conversations, buf_str(&id), &found);
        struct sstore_conv *c = nullptr;
        if (found) {
            c = &s->conversations.items[i];
            buf_clear(&c->state);
        } else {
            c = SSTORE_INSERT(s->conversations, s->a, i);
            buf_init(&c->id, s->a);
            buf_put(&c->id, buf_str(&id));
            buf_init(&c->state, s->a);
        }
        c->version = sstore_column_int(st, 1);
        sstore_column(st, 2, &c->state);
        buf_drop(&id);
    }
    sqlite3_finalize(st);
    return rc;
}

STATUS static enum status load_timings(struct sstore_store *s, struct error *err) {
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db, "SELECT repo, name, source, seconds, at FROM timings", nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    struct sproto_timings times = {.a = alloc_heap()};
    bool row = true;
    enum status rc = status_ok;
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct sproto_timing *t = DECL_PUSH(times, alloc_heap());
        buf_init(&t->repo, alloc_heap());
        buf_init(&t->name, alloc_heap());
        buf_init(&t->source, alloc_heap());
        sstore_column(st, 0, &t->repo);
        sstore_column(st, 1, &t->name);
        sstore_column(st, 2, &t->source);
        t->seconds = sstore_column_int(st, 3);
        t->at = sstore_column_int(st, 4);
    }
    sqlite3_finalize(st);
    if (rc == status_ok) {
        for (size_t i = 0; i < times.len; i++) {
            sstore_add_timing(s, &times.items[i]);
        }
    }
    sproto_timings_drop(&times);
    return rc;
}

// A query's rows of two text columns, into pairs kept in their order (keys may repeat).
struct sstore_rows2 {
    struct allocator *a;
    struct sstore_pair *items;
    size_t len;
    size_t cap;
};

static void rows2_drop(struct sstore_rows2 *l) {
    sstore_pairs_drop((struct sstore_pairs *)l);
}

STATUS static enum status pairs_of(const struct sstore_store *s, const char *sql, struct sstore_rows2 *out, struct error *err) {
    *out = (struct sstore_rows2){0};
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db, sql, nullptr, 0, &st, err) != status_ok) return status_failed;
    bool row = true;
    enum status rc = status_ok;
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct sstore_pair *p = DECL_PUSH(*out, alloc_heap());
        buf_init(&p->key, alloc_heap());
        buf_init(&p->value, alloc_heap());
        sstore_column(st, 0, &p->key);
        sstore_column(st, 1, &p->value);
    }
    sqlite3_finalize(st);
    if (rc != status_ok) rows2_drop(out);
    return rc;
}

STATUS static enum status load_landing(struct sstore_store *s, struct error *err) {
    static const char *const columns[] = {"delivery", "problem_head"};
    for (size_t i = 0; i < 2; i++) {
        int64_t have = 0;
        if (sstore_count(s->db, "SELECT COUNT(*) FROM pragma_table_info('landing') WHERE name = ?",
                     SSTORE_ARGS(SSTORE_TEXT(str_from(columns[i]))), &have, err) != status_ok) {
            return status_failed;
        }
        if (have == 0) {
            char sql[128];
            snprintf(sql, sizeof sql, "ALTER TABLE landing ADD COLUMN %s TEXT NOT NULL DEFAULT ''", columns[i]);
            if (sstore_exec(s->db, sql, nullptr, 0, err) != status_ok) return status_failed;
        }
    }
    int64_t told_col = 0;
    if (sstore_count(s->db, "SELECT COUNT(*) FROM pragma_table_info('landing') WHERE name = 'told'", nullptr, 0,
                 &told_col, err) != status_ok) {
        return status_failed;
    }
    if (told_col != 0) {
        if (sstore_begin(s->db, err) != status_ok) return status_failed;
        if (sstore_exec(s->db,
                    "INSERT OR IGNORE INTO land_told (key, session)\n"
                    "\t\tSELECT landing.key, links.session FROM landing JOIN links ON links.key = landing.key WHERE "
                    "landing.told != 0",
                    nullptr, 0, err) != status_ok ||
            sstore_exec(s->db, "ALTER TABLE landing DROP COLUMN told", nullptr, 0, err) != status_ok) {
            sstore_rollback(s->db);
            return status_failed;
        }
        if (sstore_commit(s->db, err) != status_ok) return status_failed;
    }
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db, "SELECT key, problem, delivery, problem_head FROM landing", nullptr, 0, &st, err) !=
        status_ok) {
        return status_failed;
    }
    bool row = true;
    enum status rc = status_ok;
    struct buf key;
    struct buf delivery;
    buf_init(&key, alloc_heap());
    buf_init(&delivery, alloc_heap());
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        buf_clear(&key);
        buf_clear(&delivery);
        sstore_column(st, 0, &key);
        sstore_column(st, 2, &delivery);
        struct sstore_row *r = sstore_row_at(s, buf_str(&key));
        if (r == nullptr) continue;
        r->land = true;
        buf_clear(&r->problem);
        sstore_column(st, 1, &r->problem);
        buf_clear(&r->problem_head);
        sstore_column(st, 3, &r->problem_head);
        if (delivery.len > 0) {
            decl_drop(&sproto_delivery_decl, &r->delivery);
            rc = decl_json_read(&sproto_delivery_decl, buf_str(&delivery), &r->delivery, s->a, err);
        } else if (sstore_row_done(r)) {
            buf_clear(&r->problem);
            buf_clear(&r->problem_head);
            r->delivery.done = true;
            for (size_t i = 0; i < r->links.len; i++) {
                sstore_names_add(&r->told, buf_str(&r->links.items[i].key));
            }
        }
    }
    sqlite3_finalize(st);
    buf_drop(&key);
    buf_drop(&delivery);
    if (rc != status_ok) return rc;

    struct sstore_rows2 told;
    if (pairs_of(s, "SELECT key, session FROM land_told", &told, err) != status_ok) return status_failed;
    for (size_t i = 0; i < told.len; i++) {
        struct sstore_row *r = sstore_row_at(s, buf_str(&told.items[i].key));
        if (r != nullptr && r->land) sstore_names_add(&r->told, buf_str(&told.items[i].value));
    }
    rows2_drop(&told);

    if (sstore_query(s->db, "SELECT key, handed FROM land_order", nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    buf_init(&key, alloc_heap());
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        buf_clear(&key);
        sstore_column(st, 0, &key);
        struct sstore_row *r = sstore_row_at(s, buf_str(&key));
        if (r != nullptr) r->handed = sstore_column_int(st, 1);
    }
    sqlite3_finalize(st);
    if (rc != status_ok) {
        buf_drop(&key);
        return rc;
    }

    if (sstore_query(s->db, "SELECT key FROM land_continue_pr", nullptr, 0, &st, err) != status_ok) {
        buf_drop(&key);
        return status_failed;
    }
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        buf_clear(&key);
        sstore_column(st, 0, &key);
        sstore_names_add(&s->continues, buf_str(&key));
    }
    sqlite3_finalize(st);
    buf_drop(&key);
    return rc;
}

// The owners of a database kept before PRs had one: whoever first handed each over.
STATUS static enum status first_owners(struct sstore_store *s, struct error *err) {
    struct sstore_rows2 rows;
    if (pairs_of(s, "SELECT session, url FROM history WHERE detail = 'handed over' ORDER BY rowid", &rows, err) !=
        status_ok) {
        return status_failed;
    }
    struct sstore_pairs handed = {0}; // url to the session that first handed it over
    for (size_t i = 0; i < rows.len; i++) {
        if (sstore_pairs_get(&handed, buf_str(&rows.items[i].value)) == nullptr) {
            sstore_pairs_set(&handed, buf_str(&rows.items[i].value), buf_str(&rows.items[i].key));
        }
    }
    rows2_drop(&rows);
    enum status rc = sstore_begin(s->db, err);
    struct buf owner;
    buf_init(&owner, alloc_heap());
    for (size_t i = 0; rc == status_ok && i < s->prs.len; i++) {
        const struct sstore_row *r = &s->prs.items[i].row;
        if (!r->land) continue;
        buf_clear(&owner);
        const struct buf *h = sstore_pairs_get(&handed, buf_str(&r->note.url));
        if (h != nullptr) buf_put(&owner, buf_str(h));
        if (sstore_pairs_get(&r->links, buf_str(&owner)) == nullptr) buf_clear(&owner);
        if (owner.len == 0 && r->links.len == 1) buf_put(&owner, buf_str(&r->links.items[0].key));
        if (owner.len > 0) rc = sstore_write_owner(s->db, buf_str(&s->prs.items[i].key), buf_str(&owner), err);
    }
    buf_drop(&owner);
    sstore_pairs_drop(&handed);
    if (rc != status_ok) {
        sstore_rollback(s->db);
        return rc;
    }
    return sstore_commit(s->db, err);
}

STATUS static enum status load_owners(struct sstore_store *s, struct error *err) {
    int64_t have = 0;
    if (sstore_count(s->db, "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name = 'land_owner'", nullptr, 0,
                 &have, err) != status_ok ||
        sstore_batch(s->db, own_schema, err) != status_ok) {
        return status_failed;
    }
    if (have == 0 && first_owners(s, err) != status_ok) return status_failed;
    struct sstore_rows2 owners;
    if (pairs_of(s, "SELECT key, session FROM land_owner", &owners, err) != status_ok) return status_failed;
    for (size_t i = 0; i < owners.len; i++) {
        struct sstore_row *r = sstore_row_at(s, buf_str(&owners.items[i].key));
        if (r != nullptr) {
            buf_clear(&r->owner);
            buf_put(&r->owner, buf_str(&owners.items[i].value));
        }
    }
    rows2_drop(&owners);
    return status_ok;
}

STATUS static enum status load_waiters(struct sstore_store *s, struct error *err) {
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db, "SELECT key, session, heard FROM land_waiters", nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    bool row = true;
    enum status rc = status_ok;
    struct buf key;
    struct buf session;
    struct buf heard;
    buf_init(&key, alloc_heap());
    buf_init(&session, alloc_heap());
    buf_init(&heard, alloc_heap());
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        buf_clear(&key);
        buf_clear(&session);
        buf_clear(&heard);
        sstore_column(st, 0, &key);
        sstore_column(st, 1, &session);
        sstore_column(st, 2, &heard);
        struct sstore_row *r = sstore_row_at(s, buf_str(&key));
        if (r != nullptr) sstore_pairs_set(&r->waiters, buf_str(&session), buf_str(&heard));
    }
    sqlite3_finalize(st);
    buf_drop(&key);
    buf_drop(&session);
    buf_drop(&heard);
    return rc;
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

static void approval_rec_drop(struct sstore_approval_rec *r) {
    buf_drop(&r->key);
    decl_drop(&sstore_approval_decl, &r->a);
    buf_drop(&r->session);
    decl_drop(&sstore_decision_decl, &r->decision);
}

STATUS static enum status load_approvals(struct sstore_store *s, struct error *err) {
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db,
                 "SELECT kind, id, session, approve_url, request_expires_at, reason, minutes, filed, outcome, "
                 "decided_by, grant_expires_at, scope FROM approvals",
                 nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    struct {
        struct allocator *a;
        struct sstore_approval_rec *items;
        size_t len;
        size_t cap;
    } recs = {0};
    bool row = true;
    enum status rc = status_ok;
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct sstore_approval_rec *r = DECL_PUSH(recs, s->a);
        sstore_copy(&sstore_approval_decl, &(struct sstore_approval){0}, &r->a, s->a);
        sstore_copy(&sstore_decision_decl, &(struct sstore_decision){0}, &r->decision, s->a);
        buf_init(&r->key, s->a);
        buf_init(&r->session, s->a);
        sstore_column(st, 0, &r->a.kind);
        sstore_column(st, 1, &r->a.id);
        sstore_column(st, 2, &r->session);
        sstore_column(st, 3, &r->a.approve_url);
        r->a.request_expires_at = sstore_column_int(st, 4);
        sstore_column(st, 5, &r->a.reason);
        r->a.minutes = sstore_column_int(st, 6);
        r->filed = sstore_column_int(st, 7);
        sstore_column(st, 8, &r->decision.status);
        sstore_column(st, 9, &r->decision.decided_by);
        r->decision.grant_expires_at = sstore_column_int(st, 10);
        sstore_column(st, 11, &r->a.scope);
        sstore_approval_key(&r->a, &r->key);
    }
    sqlite3_finalize(st);
    size_t i = 0;
    for (; rc == status_ok && i < recs.len; i++) {
        struct sstore_approval_rec *r = &recs.items[i];
        if (sstore_is(buf_str(&r->a.kind), SSTORE_APPROVAL_CONTINUE)) {
            // Kept from before a session chose it itself (ATC-295): one pending or approved
            // continues its session on each PR it has in flight (SES-465), and every one goes,
            // a refused one untold.
            if (!sstore_decided(&r->decision) || sstore_is(buf_str(&r->decision.status), SSTORE_APPROVAL_APPROVED)) {
                rc = sstore_continue_in_flight(s, buf_str(&r->session), err);
            }
            if (rc == status_ok) {
                rc = sstore_exec(s->db, "DELETE FROM approvals WHERE kind = ? AND id = ?",
                             SSTORE_ARGS(SSTORE_TEXT(buf_str(&r->a.kind)), SSTORE_TEXT(buf_str(&r->a.id))), err);
            }
            approval_rec_drop(r);
            continue;
        }
        bool found = false;
        size_t at = SSTORE_SEARCH(s->approvals, buf_str(&r->key), &found);
        if (found) {
            approval_rec_drop(&s->approvals.items[at]);
        } else {
            (void)SSTORE_INSERT(s->approvals, s->a, at);
        }
        s->approvals.items[at] = *r;
    }
    for (; i < recs.len; i++) {
        approval_rec_drop(&recs.items[i]);
    }
    if (recs.cap > 0) ALLOC_DROP(recs.a, recs.items, recs.cap);
    return rc;
}

// Turns each continue kept from when a session chose it for all its PRs (ATC-295) into one on
// each PR that session still has in flight (SES-465), and drops the table that kept them.
STATUS static enum status take_session_continues(struct sstore_store *s, struct error *err) {
    int64_t n = 0;
    if (sstore_count(s->db, "SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'land_continue'", nullptr,
                 0, &n, err) != status_ok) {
        return status_failed;
    }
    if (n == 0) return status_ok;
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db, "SELECT session FROM land_continue", nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    struct sstore_names sessions = {0};
    struct {
        struct allocator *a;
        struct buf *items;
        size_t len;
        size_t cap;
    } order = {0};
    bool row = true;
    enum status rc = status_ok;
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct buf *b = DECL_PUSH(order, alloc_heap());
        buf_init(b, alloc_heap());
        sstore_column(st, 0, b);
    }
    sqlite3_finalize(st);
    for (size_t i = 0; rc == status_ok && i < order.len; i++) {
        rc = sstore_continue_in_flight(s, buf_str(&order.items[i]), err);
    }
    sstore_list_drop(&decl_string, &order);
    sstore_names_drop(&sessions);
    if (rc != status_ok) return rc;
    return sstore_exec(s->db, "DROP TABLE land_continue", nullptr, 0, err);
}

STATUS static enum status load_accounts(struct sstore_store *s, struct error *err) {
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db, "SELECT provider, observed, reading FROM account", nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    bool row = true;
    enum status rc = status_ok;
    while (rc == status_ok) {
        rc = sstore_step(s->db, st, &row, err);
        if (rc != status_ok || !row) break;
        struct buf provider;
        buf_init(&provider, alloc_heap());
        sstore_column(st, 0, &provider);
        bool found = false;
        size_t i = SSTORE_SEARCH(s->accounts, buf_str(&provider), &found);
        struct sstore_account_rec *e = nullptr;
        if (found) {
            e = &s->accounts.items[i];
            decl_drop(&sproto_account_reading_decl, &e->reading);
        } else {
            e = SSTORE_INSERT(s->accounts, s->a, i);
            buf_init(&e->provider, s->a);
            buf_put(&e->provider, buf_str(&provider));
        }
        sstore_copy(&sproto_account_reading_decl, &(struct sproto_account_reading){0}, &e->reading, s->a);
        buf_put(&e->reading.provider, buf_str(&provider));
        e->reading.observed = sstore_column_int(st, 1);
        // Bytes kept as a json.RawMessage: none for none, and none for what isn't JSON.
        struct buf raw;
        buf_init(&raw, alloc_heap());
        sstore_column(st, 2, &raw);
        if (raw.len > 0) {
            struct buf check = {0};
            struct error ignored;
            if (decl_json_read(&decl_raw, buf_str(&raw), &check, alloc_heap(), &ignored) == status_ok) {
                e->reading.reading.some = true;
                buf_init(&e->reading.reading.value, s->a);
                buf_put(&e->reading.reading.value, buf_str(&check));
                buf_drop(&check);
            }
        }
        buf_drop(&raw);
        buf_drop(&provider);
    }
    sqlite3_finalize(st);
    return rc;
}

STATUS static enum status load_ci_load(struct sstore_store *s, struct error *err) {
    sqlite3_stmt *st = nullptr;
    if (sstore_query(s->db, "SELECT reading FROM ci_load WHERE id = 1", nullptr, 0, &st, err) != status_ok) {
        return status_failed;
    }
    bool row = false;
    enum status rc = sstore_step(s->db, st, &row, err);
    if (rc == status_ok && row) {
        struct buf data;
        buf_init(&data, alloc_heap());
        sstore_column(st, 0, &data);
        rc = decl_json_read(&sproto_ci_load_decl, buf_str(&data), &s->ci_load, s->a, err);
        s->has_ci_load = rc == status_ok;
        buf_drop(&data);
    }
    sqlite3_finalize(st);
    return rc;
}

static void free_store(struct sstore_store *s) {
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
        approval_rec_drop(&s->approvals.items[i]);
    }
    if (s->approvals.cap > 0) ALLOC_DROP(s->approvals.a, s->approvals.items, s->approvals.cap);
    platform_mutex_finish(&s->lock);
    struct allocator *a = s->a;
    ALLOC_DROP(a, s, 1);
}

STATUS static enum status open_inner(str path, struct sstore_store *s, struct error *err) {
    sqlite_world_memory();
    struct buf name;
    buf_init(&name, alloc_heap());
    buf_put(&name, path);
    buf_put_byte(&name, '\0');
    int rc = sqlite3_open_v2(name.ptr, &s->db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI |
                                                   SQLITE_OPEN_NOMUTEX,
                             nullptr);
    buf_drop(&name);
    if (rc != SQLITE_OK) {
        if (s->db != nullptr) {
            sstore_sql_error(s->db, err);
        } else {
            error_set(err, "%s (%d)", sqlite3_errstr(rc), rc);
        }
        return status_failed;
    }
    if (sstore_batch(s->db, "PRAGMA journal_mode = WAL", err) != status_ok ||
        sstore_batch(s->db, "PRAGMA synchronous = NORMAL", err) != status_ok) {
        return status_failed;
    }
    if (sqlite3_busy_timeout(s->db, 5000) != SQLITE_OK) {
        sstore_sql_error(s->db, err);
        return status_failed;
    }
    if (sstore_batch(s->db, schema, err) != status_ok || pr_columns(s->db, err) != status_ok ||
        approval_columns(s->db, err) != status_ok || load(s, err) != status_ok || load_timings(s, err) != status_ok ||
        load_landing(s, err) != status_ok || load_owners(s, err) != status_ok || load_waiters(s, err) != status_ok ||
        load_approvals(s, err) != status_ok || take_session_continues(s, err) != status_ok ||
        load_accounts(s, err) != status_ok || load_ci_load(s, err) != status_ok) {
        return status_failed;
    }
    return status_ok;
}

STATUS enum status sstore_open(str path, struct sstore_store **out, struct error *err) {
    *out = nullptr;
    struct allocator *a = alloc_heap();
    struct sstore_store *s = ALLOC_ZEROED(a, struct sstore_store, 1);
    s->a = a;
    platform_mutex_init(&s->lock);
    struct error inner;
    if (open_inner(path, s, &inner) != status_ok) {
        error_set(err, "opening %.*s: %s", (int)path.len, path.ptr, inner.text);
        if (s->db != nullptr) (void)sqlite3_close_v2(s->db);
        free_store(s);
        return status_failed;
    }
    *out = s;
    return status_ok;
}

STATUS enum status sstore_close(struct sstore_store *s, struct error *err) {
    enum status st = status_ok;
    if (sqlite3_close(s->db) != SQLITE_OK) {
        sstore_sql_error(s->db, err);
        (void)sqlite3_close_v2(s->db);
        st = status_failed;
    }
    free_store(s);
    return st;
}
