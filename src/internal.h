// What the store's files share (store.c, api.c, land.c, kept.c, mem.c): the records in memory and the
// sorted lists they are kept in.
#ifndef SSTORE_INTERNAL_H
#define SSTORE_INTERNAL_H

#include "../include/sstore.h"
#include <platform.h>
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

// A line waiting for a session (strip's ask).
struct sstore_ask_rec {
    int64_t id;
    struct buf session;
    struct buf text;
};

// The state, under the store's lock.
struct sstore_store {
    struct platform_mutex lock;
    struct allocator *a;
    void (*moved)(void *context); // sstore_on_moved's
    void *moved_context;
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
    struct {
        struct allocator *a;
        struct sstore_ask_rec *items;
        size_t len;
        size_t cap;
    } asks;
    int64_t last_ask;
    struct sstore_ticket_records tickets; // by key
    struct sstore_runs runs;
    int64_t runs_from; // runs first seen since are whole
    bool has_cursor;
    struct sstore_cursor cursor;
};

// ---- a session's own part, as its window keeps it (kept.c)

#define SSTORE_KEPT_PR(X)                                                                                              \
    X(record(sproto_note), note, "note")                                                                               \
    X(bool, owned, "owned", .flags = DECL_OMIT_EMPTY)                                                                  \
    X(bool, land, "land", .flags = DECL_OMIT_EMPTY)                                                                    \
    X(i64, handed, "handed", .flags = DECL_OMIT_EMPTY)                                                                 \
    X(bool, continues, "continues", .flags = DECL_OMIT_EMPTY)                                                          \
    X(bool, told, "told", .flags = DECL_OMIT_EMPTY)                                                                    \
    X(string, problem, "problem", .flags = DECL_OMIT_EMPTY)                                                            \
    X(string, problem_head, "problemHead", .flags = DECL_OMIT_EMPTY)                                                   \
    X(bool, waits, "waits", .flags = DECL_OMIT_EMPTY)                                                                  \
    X(string, heard, "heard", .flags = DECL_OMIT_EMPTY)                                                                \
    X(bool, delivered, "delivered", .flags = DECL_OMIT_EMPTY)                                                          \
    X(bool, quiet, "quiet", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(sstore_kept_pr, SSTORE_KEPT_PR);

#define SSTORE_KEPT_GRANT(X)                                                                                           \
    X(record(sstore_approval), approval, "approval")                                                                   \
    X(i64, filed, "filed")                                                                                             \
    X(record(sstore_decision), decision, "decision")
DECL_RECORD(sstore_kept_grant, SSTORE_KEPT_GRANT);

// version and state are the conversation's, history its PRs' changes, asks the lines waiting for it.
#define SSTORE_KEPT(X)                                                                                                 \
    X(i64, version, "version", .flags = DECL_OMIT_EMPTY)                                                               \
    X(string, state, "state", .flags = DECL_OMIT_EMPTY)                                                                \
    X(list(record(sproto_note)), history, "history", .flags = DECL_OMIT_EMPTY)                                         \
    X(list(record(sstore_kept_pr)), prs, "prs", .flags = DECL_OMIT_EMPTY)                                              \
    X(list(string), asks, "asks", .flags = DECL_OMIT_EMPTY)                                                            \
    X(list(record(sstore_kept_grant)), grants, "grants", .flags = DECL_OMIT_EMPTY)
DECL_RECORD(sstore_kept, SSTORE_KEPT);

void sstore_row_drop(struct sstore_row *r);
void sstore_row_copy(const struct sstore_row *src, struct sstore_row *dst, struct allocator *a);
void sstore_pairs_drop(struct sstore_pairs *p);
void sstore_pairs_remove(struct sstore_pairs *p, str key);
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

// Says a session's own part changed (sstore_on_moved); the records' ends.
void sstore_moved(struct sstore_store *s);
void sstore_approval_rec_drop(struct sstore_approval_rec *r);
void sstore_ask_drop(struct sstore_ask_rec *a);

// Marks the row at key for landing, the last in line, if it isn't already; takes it for session if
// nobody owns it, saying whether it did; records whether its owner goes on once it lands.
void sstore_mark(struct sstore_store *s, str key);
bool sstore_claim(struct sstore_store *s, str key, str session);
void sstore_set_continue(struct sstore_store *s, str key, bool on);
bool sstore_owns_in_flight(const struct sstore_store *s, str session);
// What a session hears of a PR that has no more to do: delivered, or closed without landing.
void sstore_finished(const struct sstore_store *s, const struct sstore_row *r, struct buf *out);
void sstore_add_ticket_record(struct sstore_store *s, const struct sstore_row *r, bool keep_open);
// Everything waiting for session, joined by blank lines, into text, and the newest one's id; 0 for none.
int64_t sstore_asks(const struct sstore_store *s, str session, struct buf *text);

// Now, in Unix seconds and nanoseconds, as gotime's Time::now had it.
int64_t sstore_now_nanos(void);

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

// Whether s and the zero-terminated literal are the same.
bool sstore_is(str s, const char *literal);

#endif
