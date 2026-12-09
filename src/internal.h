// What the store's files share (store.c, api.c, import.c, mem.c): the records in memory, the
// sorted lists they are kept in, and SQLite's statements in the Go driver's words.
#ifndef SSTORE_INTERNAL_H
#define SSTORE_INTERNAL_H

#include "../include/sstore.h"
#include <platform.h>
#include <sqlite3.h>
#include <string.h>

// ---- sorted lists (mem.c)
//
// A list whose items begin with a struct buf, their key, kept in the keys' byte order: the Rust's
// BTreeMap and BTreeSet. SSTORE_SEARCH finds key's place, *found whether it is there; SSTORE_INSERT makes
// a zeroed item at a place, moving the rest up; SSTORE_REMOVE takes one out once its contents are
// dropped.
size_t sstore_search(const void *items, size_t len, size_t size, str key, bool *found);
void *sstore_list_insert(struct allocator **a, void *items, size_t *len, size_t *cap, size_t size, size_t align,
                     struct allocator *alloc, size_t at);
void sstore_list_remove(void *items, size_t *len, size_t size, size_t at);
// A list with no items yet finds nothing, which this says where the analyzer sees it.
static inline size_t sstore_search_in(const void *items, size_t len, size_t size, str key, bool *found) {
    if (items == nullptr) {
        *found = false;
        return 0;
    }
    return sstore_search(items, len, size, key, found);
}
#define SSTORE_SEARCH(list, key, found) sstore_search_in((list).items, (list).len, sizeof *(list).items, (key), (found))
#define SSTORE_INSERT(list, alloc, at)                                                                                 \
    ((typeof((list).items))sstore_list_insert(&(list).a, (void *)&(list).items, &(list).len, &(list).cap,             \
                                          sizeof *(list).items, alignof(typeof(*(list).items)), (alloc), (at)))
#define SSTORE_REMOVE(list, at) sstore_list_remove((list).items, &(list).len, sizeof *(list).items, (at))

// A value of a declared type copied whole into dst (which owns nothing yet), its text and lists
// from a: the Rust's clone. Whether two values are the same, field by field: its PartialEq.
void sstore_copy(const struct decl_type *type, const void *src, void *dst, struct allocator *a);
bool sstore_equal(const struct decl_type *type, const void *x, const void *y);
// Drops a list(record) or list(string) of type's items, leaving it empty.
void sstore_list_drop(const struct decl_type *type, void *list);

// Sets SQLite's allocation to ix/base's heap once in the process, before its first connection
// (kb c-world-memory-model).
void sstore_sqlite_memory(void);

// ---- the records in memory (store.rs)

// A session and its pane (links), or a session and the problem it last heard (waiters).
struct sstore_pair {
    struct buf key;
    struct buf value;
};
struct sstore_pairs {
    struct allocator *a;
    struct sstore_pair *items;
    size_t len;
    size_t cap;
};


// One PR as the store holds it.
struct sstore_row {
    struct sproto_note note;
    bool stale;
    struct sstore_pairs links;     // session to pane
    bool land;                 // handed over: anvil or, on GitHub, strip-owner lands it
    struct buf problem;        // what stops it landing
    struct buf problem_head;   // the head problem was found on, "" for one about no head
    struct sstore_names told;  // the sessions that have heard problem, or that it finished
    int64_t handed;            // when it was handed over, its place in the line
    struct buf owner;          // the one session that hears its landing
    struct sstore_pairs waiters;   // the sessions waiting on it from outside
    struct sproto_delivery delivery; // how far a merged PR handed over has come since
};

struct sstore_keyed_row {
    struct buf key;
    struct sstore_row row;
};

struct sstore_conv {
    struct buf id;
    int64_t version;
    struct buf state;
};

struct sstore_history {
    struct buf session;
    struct sstore_notes list;
};

struct sstore_timing_list {
    struct buf key; // repo, NUL, name
    struct sproto_timings list;
};

struct sstore_account_rec {
    struct buf provider;
    struct sproto_account_reading reading;
};

// A grant a session asked for, as the store keeps it.
struct sstore_approval_rec {
    struct buf key;
    struct sstore_approval a;
    struct buf session;
    int64_t filed;
    struct sstore_decision decision;
};

// The state in memory and the database, under the store's lock.
struct sstore_store {
    struct platform_mutex lock;
    struct allocator *a;
    sqlite3 *db;
    struct {
        struct allocator *a;
        struct sstore_keyed_row *items;
        size_t len;
        size_t cap;
    } prs;
    struct {
        struct allocator *a;
        struct sstore_history *items;
        size_t len;
        size_t cap;
    } history;
    struct {
        struct allocator *a;
        struct sstore_conv *items;
        size_t len;
        size_t cap;
    } conversations;
    struct sstore_names continues;
    struct {
        struct allocator *a;
        struct sstore_timing_list *items;
        size_t len;
        size_t cap;
    } timings;
    struct {
        struct allocator *a;
        struct sstore_account_rec *items;
        size_t len;
        size_t cap;
    } accounts;
    bool has_ci_load;
    struct sproto_ci_load ci_load;
    struct {
        struct allocator *a;
        struct sstore_approval_rec *items;
        size_t len;
        size_t cap;
    } approvals;
};

void sstore_row_drop(struct sstore_row *r);
void sstore_row_copy(const struct sstore_row *src, struct sstore_row *dst, struct allocator *a);
void sstore_pairs_drop(struct sstore_pairs *p);
// value at key, nullptr for none; sets key's value; whether key is there.
const struct buf *sstore_pairs_get(const struct sstore_pairs *p, str key);
void sstore_pairs_set(struct sstore_pairs *p, str key, str value);
bool sstore_names_has(const struct sstore_names *n, str name);
void sstore_names_add(struct sstore_names *n, str name);
void sstore_names_remove(struct sstore_names *n, str name);

// The row at key, nullptr for none (until the rows next change).
struct sstore_row *sstore_row_at(struct sstore_store *s, str key);
// The row at key made if missing (zeroed), and its place.
struct sstore_row *sstore_row_put(struct sstore_store *s, str key);

// Puts row (taken whole) at key, dropping the one there; sets id's conversation.
void sstore_put_row(struct sstore_store *s, str key, struct sstore_row *row);
void sstore_put_conv(struct sstore_store *s, str id, int64_t version, str state);

// The row's state, as store.rs's Row methods say it.
bool sstore_row_done(const struct sstore_row *r);
bool sstore_row_delivering(const struct sstore_row *r);
bool sstore_row_in_flight(const struct sstore_row *r);
bool sstore_row_waits(const struct sstore_row *r, str session);
bool sstore_row_remote_over(const struct sstore_row *r);
bool sstore_row_remote_waits(const struct sstore_row *r, str session);
// r was handed over ahead of o.
bool sstore_row_before(const struct sstore_row *r, const struct sstore_row *o);

// The median of name's recent times on repo, 0 with none (under the lock).
int64_t sstore_usual_secs(const struct sstore_store *s, str repo, str name);
// The store's times as strip-protocol's posts take them.
struct sproto_usual sstore_usual_of(const struct sstore_store *s);
void sstore_add_timing(struct sstore_store *s, const struct sproto_timing *t);

// A PR as a conversation's strip shows it (view), and the same but for the steps to come
// (noted), into *out (a's).
void sstore_view(const struct sstore_store *s, const struct sstore_row *r, struct allocator *a, struct sproto_note *out);
void sstore_noted(const struct sstore_store *s, const struct sstore_row *r, struct allocator *a, struct sproto_note *out);
// Adds n (a copy) to session's history, the oldest going past SSTORE_HISTORY_KEPT.
void sstore_remember(struct sstore_store *s, str session, const struct sproto_note *n);

// The stages column's fields of a note, the same in two notes.
bool sstore_stages_equal(const struct sproto_note *x, const struct sproto_note *y);

// Writes through to the database.
STATUS enum status sstore_write_row(sqlite3 *db, const struct sstore_row *r, struct error *err);
STATUS enum status sstore_write_link(sqlite3 *db, str key, str session, str pane, struct error *err);
STATUS enum status sstore_write_history(sqlite3 *db, str session, const struct sproto_note *n, struct error *err);
STATUS enum status sstore_trim_history(sqlite3 *db, str session, struct error *err);
STATUS enum status sstore_write_timings(sqlite3 *db, const struct sproto_timing *times, size_t count, struct error *err);
STATUS enum status sstore_write_owner(sqlite3 *db, str key, str session, struct error *err);
STATUS enum status sstore_write_landing(const struct sstore_store *s, const struct sstore_row *r, struct error *err);
STATUS enum status sstore_write_delivery(const struct sstore_store *s, const struct sstore_row *r, struct error *err);

// Marks the row at key for landing, the last in line, if it isn't already; takes it for session if
// nobody owns it (*took); records whether its owner goes on once it lands; has session continue
// on each PR it owns still in flight.
STATUS enum status sstore_mark(struct sstore_store *s, str key, struct error *err);
STATUS enum status sstore_claim(struct sstore_store *s, str key, str session, bool *took, struct error *err);
STATUS enum status sstore_set_continue(struct sstore_store *s, str key, bool on, struct error *err);
STATUS enum status sstore_continue_in_flight(struct sstore_store *s, str session, struct error *err);
bool sstore_owns_in_flight(const struct sstore_store *s, str session);
// What a session hears of a PR that has no more to do: delivered, or closed without landing.
void sstore_finished(const struct sstore_store *s, const struct sstore_row *r, struct buf *out);
STATUS enum status sstore_add_ticket_record(const struct sstore_store *s, const struct sstore_row *r, bool keep_open,
                                        struct error *err);
// Everything waiting for session, joined by blank lines, and the newest one's id; 0 for none.
STATUS enum status sstore_asks(const struct sstore_store *s, str session, struct buf *text, int64_t *last, struct error *err);

// Now, in Unix seconds and nanoseconds, as gotime's Time::now had it.
int64_t sstore_now_nanos(void);

// ---- SQLite in the Go driver's words

// One statement parameter: text, an integer, a blob (a null pointer with length 0 still a blob of
// none), or NULL.
enum sstore_arg_kind : uint8_t {
    sstore_arg_text,
    sstore_arg_int,
    sstore_arg_blob,
    sstore_arg_null,
};
struct sstore_arg {
    enum sstore_arg_kind kind;
    int64_t i;
    str s;
};
#define SSTORE_TEXT(x) ((struct sstore_arg){.kind = sstore_arg_text, .s = (x)})
#define SSTORE_INT(x) ((struct sstore_arg){.kind = sstore_arg_int, .i = (int64_t)(x)})
#define SSTORE_BLOB(x) ((struct sstore_arg){.kind = sstore_arg_blob, .s = (x)})
#define SSTORE_NULL ((struct sstore_arg){.kind = sstore_arg_null})
#define SSTORE_ARGS(...)                                                                                               \
    (const struct sstore_arg[]){__VA_ARGS__}, sizeof((const struct sstore_arg[]){__VA_ARGS__}) / sizeof(struct sstore_arg)

// SQLite's failure as the Go's driver, modernc.org/sqlite, words it: SQLite's text for the code,
// then its message for the statement when that says more, then the code ("constraint failed: NOT
// NULL constraint failed: account.reading (1299)").
void sstore_sql_error(sqlite3 *db, struct error *err);
// Runs one statement with args; runs a batch of statements with none.
STATUS enum status sstore_exec(sqlite3 *db, const char *sql, const struct sstore_arg *args, size_t count, struct error *err);
STATUS enum status sstore_batch(sqlite3 *db, const char *sql, struct error *err);
// Prepares a query with args (finish it with sqlite3_finalize); steps it, *row whether one came.
STATUS enum status sstore_query(sqlite3 *db, const char *sql, const struct sstore_arg *args, size_t count,
                            sqlite3_stmt **out, struct error *err);
STATUS enum status sstore_step(sqlite3 *db, sqlite3_stmt *st, bool *row, struct error *err);
// A query's one integer (COUNT(*) and the like).
STATUS enum status sstore_count(sqlite3 *db, const char *sql, const struct sstore_arg *args, size_t count, int64_t *out,
                            struct error *err);
// A column's text or blob bytes appended to out (an integer as its digits, NULL as none), its
// integer, its 0 or 1.
void sstore_column(sqlite3_stmt *st, int i, struct buf *out);
int64_t sstore_column_int(sqlite3_stmt *st, int i);
// A transaction: begun, committed, rolled back (after a failure, whose err it keeps).
STATUS enum status sstore_begin(sqlite3 *db, struct error *err);
STATUS enum status sstore_commit(sqlite3 *db, struct error *err);
void sstore_rollback(sqlite3 *db);

// JSON as Go's json.Marshal writes it, through decl; a list as Go writes a nil slice: null when
// empty.
void sstore_marshal(const struct decl_type *type, const void *value, struct buf *out);

// The one line a session hears of its request's decision.
void sstore_grant_outcome(const struct sstore_approval_rec *a, struct sproto_clock now, struct buf *out);

// Go's path.Base: the last element, trailing slashes dropped; "." for none, "/" for only slashes.
str sstore_path_base(str p);

// Go's json.Unmarshal of params into value (which owns nothing yet) as type: no text fails
// "unexpected end of JSON input", null leaves the zero value, anything else reads as decl reads.
STATUS enum status sstore_unmarshal(const struct decl_type *type, str params, void *value, struct error *err);

// The listener's next connection into *out; *none once it is closed (sys.c).
STATUS enum status sstore_listener_accept(struct sstore_listener *l, struct platform_stream *out, bool *none,
                                          struct error *err);

// Whether s and the zero-terminated literal are the same.
bool sstore_is(str s, const char *literal);

#endif
